// ltm.c 的移植（M5a）+ ldebug.c 的命名回溯子集（varinfo/getobjname）。
//
// 5.5.1 关键事实（决定 ltm 与基础算术语义不可分）：字符串算术强转
// **不是** VM 内联逻辑，而是字符串元表上的 __add..__unm 元方法
// （lstrlib.c:332 stringmetamethods）——没有字符串元表就没有 "5"+1。
// init() 装配该元表，行为对齐参考 lua（含 string 库的默认发行版）。
//
// 指针纪律（宪法 3）：本模块各函数收 `const Value*`（栈/k 数组/堆对象
// 内地址）以保留 varinfo 的**身份**（参考同款：错误消息按地址找变量
// 名）。跨调用点只使用索引；指针在"可能重分配栈"的调用之后不再解引
// 用——参考注释（ltm.c:169）保证无元方法路径不碰栈，成立。
module;
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

export module lua.ltm;

import lua.core;
import lua.err;
import lua.obj;
import lua.state;
import lua.gc;
import lua.num;
import lua.proto;

export namespace lua::ltm {

using state::CallInfo;
using state::VM;
using proto::Instruction;
using state::UpVal;
using state::is_function;

/// TMS 事件序（ltm.h ORDER TM，与 codegen MMBIN 事件号一致）
enum Tms : int {
  TmIndex, TmNewindex, TmGc, TmMode, TmLen, TmEq,
  TmAdd, TmSub, TmMul, TmMod, TmPow, TmDiv, TmIdiv,
  TmBand, TmBor, TmBxor, TmShl, TmShr, TmUnm, TmBnot,
  TmLt, TmLe, TmConcat, TmCall, TmClose, TmN
};

/// LUA_OP* 编号（lua.h）；(op - OpAdd) + TmAdd 映射到 TM 事件
enum Ops : int {
  OpAdd, OpSub, OpMul, OpMod, OpPow, OpDiv, OpIdiv,
  OpBand, OpBor, OpBxor, OpShl, OpShr, OpUnm, OpBnot
};

inline constexpr int kMaxTagLoop = 100;  // MAXTAGLOOP

inline constexpr std::string_view kTmName[TmN] = {
    "__index",  "__newindex", "__gc",     "__mode", "__len",
    "__eq",     "__add",      "__sub",    "__mul",  "__mod",
    "__pow",    "__div",      "__idiv",   "__band", "__bor",
    "__bxor",   "__shl",      "__shr",    "__unm",  "__bnot",
    "__lt",     "__le",       "__concat", "__call", "__close"};

// ---------- 元方法查找（luaT_gettm / gettmbyobj） ----------
inline const Value* gettm(VM& vm, obj::Table* mt, int event) {
  if (mt == nullptr) return nullptr;
  Value k;
  set_gc(&k, reinterpret_cast<GCObject*>(vm.tmname[event]));
  const Value* v = vm.gc_.t_get(mt, k);
  return (v != nullptr && !is_nil(v)) ? v : nullptr;  // notm
}
inline const Value* gettmbyobj(VM& vm, const Value* o, int event) {
  return gettm(vm, vm.metatable_of(*o), event);
}

// ---------- 命名回溯（ldebug.c findsetreg/getobjname 移植） ----------
inline int filterpc(int pc, int jmptarget) { return pc < jmptarget ? -1 : pc; }

/// findsetreg（ldebug.c:443）：lastpc 之前最后一条改写 reg 的指令
inline int findsetreg(const proto::Proto& p, int lastpc, int reg) {
  int setreg = -1;
  int jmptarget = 0;
  if (const int op0 = proto::get_op(p.code[static_cast<std::size_t>(lastpc)]);
      proto::kOpModes[op0] & (1 << 7))  // testMMMode：MMBIN 未真正执行
    lastpc--;
  for (int pc = 0; pc < lastpc; pc++) {
    const Instruction i = p.code[static_cast<std::size_t>(pc)];
    const int op = proto::get_op(i);
    const int a = proto::get_a(i);
    bool change = false;
    switch (op) {
      case proto::OP_LOADNIL: {
        const int b = proto::get_b(i);
        change = (a <= reg && reg <= a + b);
      } break;
      case proto::OP_TFORCALL:
        change = (reg >= a + 2);
        break;
      case proto::OP_CALL: case proto::OP_TAILCALL:
        change = (reg >= a);
        break;
      case proto::OP_JMP: {
        const int dest = pc + 1 + proto::get_sj(i);
        if (dest <= lastpc && dest > jmptarget) jmptarget = dest;
      } break;
      default:
        change = (proto::op_sets_a(op) && reg == a);
        break;
    }
    if (change) setreg = filterpc(pc, jmptarget);
  }
  return setreg;
}

inline const std::string* kname(const proto::Proto& p, int index) {
  const auto& k = p.k[static_cast<std::size_t>(index)];
  return k.tag == proto::Constant::Str ? &k.s : nullptr;
}
inline const std::string* upvalname(const proto::Proto& p, int idx) {
  return p.upvalues[static_cast<std::size_t>(idx)].name
      ? &*p.upvalues[static_cast<std::size_t>(idx)].name
      : nullptr;
}

/// luaF_getlocalname（lfunc.c:303）：第 local_number 个活跃局部（1 基）
inline const std::string* get_localname(const proto::Proto& p,
                                        int local_number, int pc) {
  for (std::size_t i = 0;
       i < p.locvars.size() && p.locvars[i].startpc <= pc; i++) {
    if (pc < p.locvars[i].endpc) {
      local_number--;
      if (local_number == 0)
        return p.locvars[i].varname ? &*p.locvars[i].varname : nullptr;
    }
  }
  return nullptr;
}

/// basicgetobjname（ldebug.c:497）：局部名 → 赋值指令回溯（MOVE/GETUPVAL/
/// LOADK/LOADKX 子集）
inline const char* basicgetobjname(const proto::Proto& p, int* ppc, int reg,
                                   const std::string** name) {
  int pc = *ppc;
  if (const std::string* n = get_localname(p, reg + 1, pc)) {
    *name = n;
    return "local";
  }
  *ppc = pc = findsetreg(p, pc, reg);
  if (pc != -1) {
    const Instruction i = p.code[static_cast<std::size_t>(pc)];
    switch (const int op = proto::get_op(i)) {
      case proto::OP_MOVE: {
        const int b = proto::get_b(i);
        if (b < proto::get_a(i)) return basicgetobjname(p, ppc, b, name);
      } break;
      case proto::OP_GETUPVAL:
        if (const std::string* n = upvalname(p, proto::get_b(i))) {
          *name = n;
          return "upvalue";
        }
        break;
      case proto::OP_LOADK:
        if (const std::string* n = kname(p, proto::get_bx(i))) {
          *name = n;
          return "constant";
        }
        break;
      case proto::OP_LOADKX:
        if (const std::string* n =
                kname(p, proto::get_ax(p.code[static_cast<std::size_t>(pc + 1)]))) {
          *name = n;
          return "constant";
        }
        break;
      default:
        (void)op;
        break;
    }
  }
  return nullptr;
}

inline void rname(const proto::Proto& p, int pc, int c,
                  const std::string** name) {
  static const std::string kUnknown = "?";
  const char* what = basicgetobjname(p, &pc, c, name);
  if (!(what != nullptr && what[0] == 'c'))  // 非常量名 → "?"
    *name = &kUnknown;
}

/// isEnv（ldebug.c:551）：索引基是 _ENV 则报 "global"，否则 "field"
inline const char* is_env(const proto::Proto& p, int pc, Instruction i,
                          bool isup, const std::string*& scratch) {
  const int t = proto::get_b(i);
  const std::string* name = nullptr;
  if (isup) {
    name = upvalname(p, t);
  } else {
    // 参考 isEnv 要求 `what == strlocal || what == strupval`——**只认局部变量
    // 或上值**。只判 nullptr 会把常量也算进来：errors.lua:169 的
    // `('_ENV').x` 里 `'_ENV'` 是**字符串常量**（LOADK），参考因此报
    // "field 'x'"，本侧曾误报 "global 'x'"。
    const char* what = basicgetobjname(p, &pc, t, &name);
    if (what == nullptr ||
        (std::strcmp(what, "local") != 0 && std::strcmp(what, "upvalue") != 0))
      name = nullptr;
  }
  (void)scratch;
  return (name != nullptr && *name == "_ENV") ? "global" : "field";
}

/// getobjname（ldebug.c:574）：表访问类指令的命名（GETTABUP/GETTABLE/
/// GETVARG/GETI/GETFIELD/SELF）
inline const char* getobjname(const proto::Proto& p, int lastpc, int reg,
                              const std::string** name) {
  int scan = lastpc;
  const char* kind = basicgetobjname(p, &scan, reg, name);
  if (kind != nullptr) return kind;
  if (scan != -1) {
    const Instruction i = p.code[static_cast<std::size_t>(scan)];
    switch (const int op = proto::get_op(i)) {
      case proto::OP_GETTABUP: {
        if (const std::string* n = kname(p, proto::get_c(i))) *name = n;
        static const std::string kQ = "?";
        if (*name == nullptr) *name = &kQ;
        return is_env(p, scan, i, true, *name);
      }
      case proto::OP_GETTABLE: case proto::OP_GETVARG: {
        rname(p, scan, proto::get_c(i), name);
        return is_env(p, scan, i, false, *name);
      }
      case proto::OP_GETI: {
        static const std::string kIntIdx = "integer index";
        *name = &kIntIdx;
        return "field";
      }
      case proto::OP_GETFIELD: {
        if (const std::string* n = kname(p, proto::get_c(i)))
          *name = n;
        else {
          static const std::string kQ = "?";
          *name = &kQ;
        }
        return is_env(p, scan, i, false, *name);
      }
      case proto::OP_SELF: {
        if (const std::string* n = kname(p, proto::get_c(i)))
          *name = n;
        else {
          static const std::string kQ = "?";
          *name = &kQ;
        }
        return "method";
      }
      default:
        (void)op;
        break;
    }
  }
  return nullptr;
}

/// 元方法名的短形。参考是 `getshrstr(G(L)->tmname[tm]) + 2`——**跳过 "__"
/// 前缀**，所以 `__lt` 报错写的是 `'lt'`（实测：`setmetatable({}, {__lt =
/// string.rep}) < "x"` → "bad argument #1 to 'lt'"）。
inline const std::string* tmname_short(int event) {
  // 越界夹取：event 来自 OP_MMBIN 的 C 域，正常字节码只可能是合法事件号，但
  // **手造/加载来的字节码可以写任何数**。参考直接 `tmname[tm]` 也越界，我们不跟
  // 它比谁崩得更好看——这一条是避免 UB，不是对齐行为（ nets 覆盖不到，也不该覆盖）。
  if (event < 0 || event >= TmN) event = 0;
  static const std::array<std::string, TmN> kShort = [] {
    std::array<std::string, TmN> a{};
    for (int i = 0; i < TmN; i++) a[i] = std::string(kTmName[i]).substr(2);
    return a;
  }();
  return &kShort[static_cast<std::size_t>(event)];
}

/// funcnamefromcode（ldebug.c:617）：给"**调用者帧正在执行的那条指令**"找一个
/// 名字。返回 namewhat（"local"/"global"/"field"/"upvalue"/"constant"/
/// "method"/"metamethod"/"for iterator"），name 输出名字本身。
///
/// 两条容易抄错的地方，都是实测：
///   * **OP_GETVARG 不在表里**（参考的 getobjname 有它、funcnamefromcode 没有），
///     所以经变参索引触发 __index 时报不出名字，退回全局搜索。
///   * OP_EQI/OP_EQK 不触发元方法，参考明确注释没有它们的 case。
inline const char* funcname_fromcode(const proto::Proto& p, int pc,
                                     const std::string** name) {
  const Instruction i = p.code[static_cast<std::size_t>(pc)];
  int tm = -1;
  switch (const int op = proto::get_op(i)) {
    case proto::OP_CALL: case proto::OP_TAILCALL:
      return getobjname(p, pc, proto::get_a(i), name);
    case proto::OP_TFORCALL: {  // 泛型 for 的迭代器
      static const std::string kForIterator = "for iterator";
      *name = &kForIterator;
      return "for iterator";
    }
    case proto::OP_SELF: case proto::OP_GETTABUP: case proto::OP_GETTABLE:
    case proto::OP_GETI: case proto::OP_GETFIELD:
      tm = TmIndex;
      break;
    case proto::OP_SETTABUP: case proto::OP_SETTABLE: case proto::OP_SETI:
    case proto::OP_SETFIELD:
      tm = TmNewindex;
      break;
    case proto::OP_MMBIN: case proto::OP_MMBINI: case proto::OP_MMBINK:
      tm = proto::get_c(i);
      break;
    case proto::OP_UNM: tm = TmUnm; break;
    case proto::OP_BNOT: tm = TmBnot; break;
    case proto::OP_LEN: tm = TmLen; break;
    case proto::OP_CONCAT: tm = TmConcat; break;
    case proto::OP_EQ: tm = TmEq; break;
    case proto::OP_LT: case proto::OP_LTI: case proto::OP_GTI:
      tm = TmLt;
      break;
    case proto::OP_LE: case proto::OP_LEI: case proto::OP_GEI:
      tm = TmLe;
      break;
    case proto::OP_CLOSE: case proto::OP_RETURN:
      tm = TmClose;
      break;
    default:
      (void)op;
      return nullptr;  // 找不到合理的名字
  }
  *name = tmname_short(tm);
  return "metamethod";
}

/// funcnamefromcall（ldebug.c:659）：按"这个帧是怎么调起来的"给帧找名字。
/// 参考还认一条 CIST_FIN → "__gc"/"metamethod"（终结器里报错），本侧**没有
/// 对应物，先不假造**：`__gc` 的报错是静默丢弃的（见 vm.cppm 的 call_gc），
/// 那条在本侧没有对应程序。
/// 参考的签名要 `lua_State *L`，只为那一条分支服务；不做它，所以本函数
/// **不接 VM**（接了就是个没人用的参数）。
inline const char* funcname_fromcall(const CallInfo& ci,
                                     const std::string** name) {
  if (ci.hooked) {  // CIST_HOOKED：钩子里报错。位置算不出（钩子是被 VM 调的，
    static const std::string kHookName("?");  // 没有调用点那条字节码可走）
    *name = &kHookName;
    return "hook";
  }
  if (ci.fin) {  // CIST_FIN：这次调用是个终结器（ldebug.c:665）
    static const std::string kGcName("__gc");
    *name = &kGcName;
    return "metamethod";
  }
  if (ci.is_c || ci.p == nullptr) return nullptr;  // C 帧没有可走的字节码
  // ci.pc 是**下一条**指令（参考 savedpc 同款），所以正在执行的是 pc-1。
  return funcname_fromcode(*ci.p->src, static_cast<int>(ci.pc) - 1, name);
}

/// getfuncname（ldebug.c:323）：给**报错函数的调用者**找名字。
/// 前提：`cis().back()` 是报错函数自己的帧（库 C 函数满足——run_c 先推帧再调用）。
/// 参考还有一条 `!(ci->callstatus & CIST_TAIL)`：尾调用只复用 **Lua** 帧
/// （luaD_pretailcall 里只有 Lua 分支置 CIST_TAIL，C 目标走 precallC 新推帧），
/// 而这条路只被 C 函数走到，所以对本侧恒真，不必加标志位。
inline const char* getfuncname(VM& vm, const std::string** name) {
  const auto& cis = vm.cis();
  if (cis.size() < 2) return nullptr;  // 没有调用者帧
  return funcname_fromcall(cis[cis.size() - 2], name);
}

/// varinfo（ldebug.c:727）：" (upvalue 'x')" / " (local 'y')" / ... / ""
inline std::string varinfo(VM& vm, const Value* o) {
  if (vm.cis().empty()) return {};
  const CallInfo& ci = vm.cis().back();  // 参考用 L->ci（C 帧无名可找）
  if (ci.is_c || ci.p == nullptr) return {};
  const proto::Proto& p = *ci.p->src;
  const int pc = static_cast<int>(ci.pc) - 1;
  // 1) getupvalname：按身份比对（开态=栈槽地址；闭态=&uv->value）
  const auto* cl = state::cl_value(&vm.s(ci.func));
  for (std::size_t i = 0; i < cl->upvals.size(); i++) {
    const UpVal* uv = cl->upvals[i];
    const bool same = (o == &state::uv_ref(uv));  // 开态=owner 栈槽地址；闭态=&uv->value
    if (same) {
      if (const std::string* n = upvalname(p, static_cast<int>(i)))
        return " (upvalue '" + *n + "')";
      return {};
    }
  }
  // 2) instack + getobjname
  const int pos = static_cast<int>(o - vm.stack().data());
  if (const int reg = pos - ci.func - 1; reg >= 0 && pos <= ci.top) {
    const std::string* name = nullptr;
    if (const char* kind = getobjname(p, pc, reg, &name); kind != nullptr && name != nullptr)
      return std::string(" (") + kind + " '" + *name + "')";
  }
  return {};
}

// ---------- 错误（ldebug.c luaG_* 族） ----------
[[noreturn]] inline void typeerror(VM& vm, const Value* o,
                                   std::string_view op) {
  vm.error(std::string("attempt to ").append(op) + " a " + vm.objtypename(*o) +
           " value" + varinfo(vm, o));
}
/// luaG_callerror（ldebug.c:767）：调用不可调用值时，先按"**怎么调的**"找名字
/// （funcnamefromcall 看当前帧的当前指令，所以 `for k in nil` 报 "for iterator"；
/// varinfo 只会看到那个 nil 来自哪个寄存器，报不出），找不到才退回 varinfo。
/// 实测：参考对 `for k in nil do end` 报
/// "attempt to call a nil value (for iterator 'for iterator')"，本侧此前只报
/// "attempt to call a nil value"（整段括号是缺的）。
[[noreturn]] inline void call_error(VM& vm, const Value* o) {
  const std::string* name = nullptr;
  if (!vm.cis().empty()) {
    if (const char* kind = funcname_fromcall(vm.cis().back(), &name);
        kind != nullptr && name != nullptr)
      vm.error(std::string("attempt to call a ") + vm.objtypename(*o) +
               " value (" + kind + " '" + *name + "')");
  }
  typeerror(vm, o, "call");
}
[[noreturn]] inline void opinterror(VM& vm, const Value* p1, const Value* p2,
                                    std::string_view op) {
  // luaG_opinterror（ldebug.c:790）：p1 非数则报 p1，否则报 p2
  if (!is_number(p1)) p2 = p1;
  typeerror(vm, p2, op);
}
[[noreturn]] inline void tointerror(VM& vm, const Value* p1, const Value* p2) {
  std::int64_t tmp = 0;
  if (!to_integer_ns(p1, &tmp)) p2 = p1;
  vm.error(std::string("number") + varinfo(vm, p2) +
           " has no integer representation");
}
[[noreturn]] inline void ordererror(VM& vm, const Value* p1, const Value* p2) {
  const std::string t1 = vm.objtypename(*p1), t2 = vm.objtypename(*p2);
  if (t1 == t2) vm.error("attempt to compare two " + t1 + " values");
  else vm.error("attempt to compare " + t1 + " with " + t2);
}
[[noreturn]] inline void concaterror(VM& vm, const Value* p1,
                                     const Value* p2) {
  // luaG_concaterror（ldebug.c:782）：p1 可串化（串或数）才报 p2，否则报 p1
  typeerror(vm, (is_string(p1) || is_number(p1)) ? p2 : p1, "concatenate");
}

// ---------- 元方法调用（luaT_callTMres / callTM / callbinTM） ----------
/// savestate 等价（lvm.c:1157）：元方法调用前把 top 抬到帧顶，push 才不
/// 踩寄存器。C 帧的 top 已由 run_c 维护在参数之上，不动。
inline void raise_top(VM& vm) {
  // **只升不降**。参考的 savestate 是"把 top 抬到 ci->top"，前提是此刻 top
  // 不可能高于 ci->top；但多返回值调用会让结果**暂时越过 ci->top**（`return
  // f()` 的 result 窗口就在 frame 的 maxstacksize 之外，luaD_precall 的
  // `L->top = func + narg + 1` 允许它）。无条件赋值会把 top 压回 ci->top，
  // 元方法调用就从那里往上写，正好盖掉那些结果——实测带 <close> 的帧
  // `return foo()` 得 (1, __close 函数, false)：locals.lua:389 的现场。
  if (!vm.cis().empty() && !vm.cis().back().is_c &&
      vm.top() < vm.cis().back().top)
    vm.top() = vm.cis().back().top;
}
// ---------- 元方法调用的让出资格 ----------
/// ltm.c:113/129 的判据：**元方法只在 Lua 代码触发时才能让出**
/// （`isLuacode(ci) = isLua(ci) && !CIST_HOOKED`）。Lua 帧触发的元方法
/// yield 之后由 `finish_op` 补做被中断的指令；C 函数触发的（table.sort 的
/// 比较器、string.gsub 的替换函数、`tostring` 的 __tostring……）走
/// `callnoyield`，yield 得到 "attempt to yield across a C-call boundary"。
/// **这不是可选的细节**：coroutine.lua 的 "yields inside metamethods" 整段
/// 与 errors.lua:401 的 "yield across" 分别钉住两侧。
inline bool tm_yieldable(VM& vm) {
  if (vm.cis().empty()) return false;
  const CallInfo& ci = vm.cis().back();
  return !ci.is_c && !ci.hooked;
}
/// 元方法调用（给 ltm 内部那些直接拿 func/narg 的调用点用）。
inline int tm_call(VM& vm, int func, int narg, int nres) {
  if (tm_yieldable(vm)) return vm.callk(func, narg, nres);
  return vm.call(func, narg, nres);
}

inline std::uint8_t call_tmres(VM& vm, const Value* f, const Value* p1,
                               const Value* p2, int res, bool raise = true) {
  if (raise) raise_top(vm);
  const Value fv = *f, a = *p1, b = *p2;  // 先拷贝：ensure 可能重分配栈
  const int func = vm.top();
  vm.ensure(func + 3);
  vm.s(func) = fv;
  vm.s(func + 1) = a;
  vm.s(func + 2) = b;
  vm.top() = func + 3;
  tm_call(vm, func, 2, 1);
  vm.s(res) = vm.s(func);
  vm.top() = func;
  return vm.s(res).tt;
}
inline void call_tm(VM& vm, const Value* f, const Value* p1, const Value* p2,
                    const Value* p3) {
  raise_top(vm);
  const Value fv = *f, a = *p1, b = *p2, c = *p3;  // 先拷贝（同上）
  const int func = vm.top();
  vm.ensure(func + 4);
  vm.s(func) = fv;
  vm.s(func + 1) = a;
  vm.s(func + 2) = b;
  vm.s(func + 3) = c;
  vm.top() = func + 4;
  tm_call(vm, func, 3, 0);
  vm.top() = func;
}

// ---------- __close（lfunc.c callclosemethod / checkclosemth） ----------
/// luaG_findlocal 子集：槽位对应当前帧的局部名（checkclosemth 报错用）
inline std::string local_name_at(VM& vm, int slot) {
  if (vm.cis().empty()) return "?";
  const CallInfo& ci = vm.cis().back();
  if (ci.is_c || ci.p == nullptr) return "?";
  const int reg = slot - ci.base;
  const int pc = static_cast<int>(ci.pc) - 1;
  if (const std::string* n = get_localname(*ci.p->src, reg + 1, pc)) return *n;
  return "?";
}
/// checkclosemth（lfunc.c:213）：值必须有 __close，否则报 non-closable
inline void check_closemth(VM& vm, int slot) {
  if (gettmbyobj(vm, &vm.s(slot), TmClose) == nullptr)
    vm.error("variable '" + local_name_at(vm, slot) +
             "' got a non-closable value");
}
/// luaF_newtbcupval（lfunc.c:238）：false/nil 跳过；否则须有 __close，登记
inline void register_tbc(VM& vm, int slot) {
  if (!is_false(&vm.s(slot))) {
    check_closemth(vm, slot);
    vm.tbclist().push_back(slot);
  }
}
/// callclosemethod（lfunc.c:222）：调 __close(obj[, err])，0 结果。
/// err=nullptr 正常关闭（1 参）；否则错误关闭（2 参，err 作第 2 参）。
inline void call_close(VM& vm, int obj_slot, const Value* err) {
  const Value* tm = gettmbyobj(vm, &vm.s(obj_slot), TmClose);
  // **元方法可能在注册之后被删掉/改坏**（locals.lua:557-562 的
  // `getmetatable(xyz).__close = nil`、:574 的 `= 4`）：参考的
  // callclosemethod 把 tm 原样压栈再 luaD_call，nil 于是报
  // "attempt to call a nil value (metamethod 'close')"（名字由**调用方**那条
  // OP_CLOSE/OP_RETURN 经 funcnamefromcode 给出，ldebug.c:644）。
  // 这里也必须走同一条：默认 nil，不能解引用空指针。
  const Value tmv = tm != nullptr ? *tm : Value{};
  const Value obj = vm.s(obj_slot);  // 先拷贝（ensure 可能搬栈）
  const Value errv = err != nullptr ? *err : Value{};
  raise_top(vm);
  const int func = vm.top();
  const int nargs = err != nullptr ? 2 : 1;
  vm.ensure(func + nargs + 1);
  vm.s(func) = tmv;
  vm.s(func + 1) = obj;
  if (err != nullptr) vm.s(func + 2) = errv;
  vm.top() = func + nargs + 1;
  // lfunc.c:107 callclosemethod：yy=1（`luaD_closeprotected`/OP_CLOSE/OP_RETURN
  // 都传 1）⇒ __close 里可以 yield，重入由 close_level / cont 那套机制收尾。
  vm.callk(func, nargs, 0);
  vm.top() = func;
}
/// luaF_close 的 tbc 部分：跑 tbclist 中槽 >= level 的所有 <close> 的
/// __close（内层先关）。err=nullptr 正常关闭；否则错误关闭（传 err）。
/// 某 __close 自身报错 → 异常上抛（tbclist 已弹掉该槽，剩余留给上层续关）。
inline void close_tbc(VM& vm, int level, const Value* err) {
  while (!vm.tbclist().empty() && vm.tbclist().back() >= level) {
    const int slot = vm.tbclist().back();
    vm.tbclist().pop_back();
    call_close(vm, slot, err);
  }
}
/// luaD_closeprotected（ldo.c:1061）：pcall 边界错误展开时关 tbc；__close
/// 再报错则换新错误对象继续关剩余的，直到无错。返回最终错误槽。
inline int closeprotected(VM& vm, int boundary, int err_slot) {
  for (;;) {
    const Value errval = vm.s(err_slot);
    try {
      close_tbc(vm, boundary, &errval);
      return err_slot;
    } catch (const Raise& r) {
      // yield 不是"__close 又报错了"：吞掉它会把挂起当错误继续关，协程状态
      // 直接烂掉（实测 y11：resume 报 "cannot resume dead coroutine"）
      if (raw_unwind(r.reason)) throw;
      err_slot = static_cast<int>(r.err_value.raw());  // 新错误，续关
    }
  }
}

/// 返回结果 tag；无元方法返回 -1（luaT_callbinTM）
inline int callbin_tm(VM& vm, const Value* p1, const Value* p2, int res,
                      int event, bool raise = true) {
  const Value* tm = gettmbyobj(vm, p1, event);
  if (tm == nullptr) tm = gettmbyobj(vm, p2, event);
  if (tm == nullptr) return -1;
  return call_tmres(vm, tm, p1, p2, res, raise);
}

/// 二元算术/位运算回退（luaT_trybinTM）
inline void trybin_tm(VM& vm, const Value* p1, const Value* p2, int res,
                      int event) {
  if (callbin_tm(vm, p1, p2, res, event) >= 0) return;
  switch (event) {
    case TmBand: case TmBor: case TmBxor: case TmShl: case TmShr: case TmBnot: {
      if (is_number(p1) && is_number(p2)) tointerror(vm, p1, p2);
      opinterror(vm, p1, p2, "perform bitwise operation on");
    }
    default:
      opinterror(vm, p1, p2, "perform arithmetic on");
  }
}
inline void trybinassoc_tm(VM& vm, const Value* p1, const Value* p2, int flip,
                           int res, int event) {
  if (flip)
    trybin_tm(vm, p2, p1, res, event);
  else
    trybin_tm(vm, p1, p2, res, event);
}
inline void trybini_tm(VM& vm, const Value* p1, std::int64_t i2, int flip,
                       int res, int event) {
  Value aux;
  set_int(&aux, i2);
  trybinassoc_tm(vm, p1, &aux, flip, res, event);
}

/// 比较元方法（luaT_callorderTM）：结果非 false 即真
inline bool callorder_tm(VM& vm, const Value* p1, const Value* p2, int event) {
  // **先抬顶，再取结果槽**。参考的前提是 `L->top.p` 已经过 savestate 抬到
  // `ci->top`（luaT_callorderTM 直接把 L->top.p 当结果槽）；本侧的解释器在
  // 表达式求值期间 top 可以停在活跃寄存器窗口里。取早了的后果不是"结果写错
  // 地方"而是**写回调用者的活槽**——正好是"等待发起的那个调用"的函数槽：
  //   local a = setmetatable({}, {__lt = function () return true end})
  //   print("x", a < 10)   -- 报 attempt to call a boolean value (global 'print')
  // （events.lua:187 的现场，2026-11-01 实测；`__add` 一族用显式目标槽，不受影响。）
  raise_top(vm);
  const int res = vm.top();  // call_tmres 里 func == res，ensure(func+3) 覆盖
  const int tag = callbin_tm(vm, p1, p2, res, event);
  if (tag >= 0) {
    // **nil 也算假**（l_isfalse：nil / false）。只判 VFALSE 会让
    // `__eq`/`__lt` 返回 nil 被当成真（events.lua:252 的 `... or nil`）。
    const bool r = !is_false(&vm.s(res));
    vm.top() = res;
    return r;
  }
  ordererror(vm, p1, p2);
}
inline bool callorderi_tm(VM& vm, const Value* p1, std::int64_t v2, int flip,
                          int isfloat, int event) {
  Value aux;
  if (isfloat)
    set_flt(&aux, static_cast<double>(v2));
  else
    set_int(&aux, v2);
  if (flip) return callorder_tm(vm, &aux, p1, event);
  return callorder_tm(vm, p1, &aux, event);
}

/// __concat 回退（luaT_tryconcatTM）：操作数在 top-2/top-1
inline void tryconcat_tm(VM& vm) {
  const int top = vm.top();
  const int p1 = top - 2;
  // **不 raise_top**：concat 的 yield 之后 `finish_op` 要按"结果槽 − 起始槽"
  // 反推还剩几个操作数（参考 luaV_finishOp 的 OP_CONCAT 分支就是这么算的），
  // 抬顶会把结果槽推到 ci->top，那个差就没了。
  if (callbin_tm(vm, &vm.s(p1), &vm.s(p1 + 1), p1, TmConcat, false) < 0)
    concaterror(vm, &vm.s(p1), &vm.s(p1 + 1));
  // **还原 top**：call_tmres 的约定是"结果写 res，top 回到抬顶后的位置"，
  // 而 luaV_concat 这一族调用方是拿 top 做算术的（`top -= 1` 把两个操作数
  // 并成一个）。不还原会让下一次迭代从帧顶往下读，读到 nil 报
  // "attempt to concatenate a nil value"（events.lua:372 的十项长链）。
  vm.top() = top;
}

/// __call（luaD_tryfuncTM）：元方法插到 func 槽下；参数上移一位
inline void tryfunc_tm(VM& vm, int func) {
  const Value* tm = gettmbyobj(vm, &vm.s(func), TmCall);
  if (tm == nullptr) call_error(vm, &vm.s(func));  // luaG_callerror，不是 typeerror
  const Value tmv = *tm;  // 拷贝：shift 可能覆盖 tm 所在栈槽
  vm.ensure(vm.top() + 2);
  for (int p = vm.top(); p > func; p--) vm.s(p) = vm.s(p - 1);
  vm.s(func) = tmv;
  vm.top()++;
}

// ---------- __index / __newindex 链（luaV_finishget / finishset） ----------
inline std::uint8_t finishget(VM& vm, const Value* t0, const Value* key,
                              int val) {
  // t 用**指针**：首迭代 = 原栈槽（varinfo 可按地址回溯变量名），后续
  // 沿 __index 链换成元表字段（堆指针，varinfo 自然无名，与参考一致）。
  const Value* t = t0;
  bool is_tab = is_table(t);
  for (int loop = 0; loop < kMaxTagLoop; loop++) {
    const Value* tm;
    if (!is_tab) {
      tm = gettmbyobj(vm, t, TmIndex);
      if (tm == nullptr) typeerror(vm, t, "index");
    } else {
      tm = gettm(vm, obj::gco2t(gc_value(t))->metatable, TmIndex);
      if (tm == nullptr) {
        set_nil(&vm.s(val));
        return tt::VNIL;
      }
    }
    if (is_function(tm)) return call_tmres(vm, tm, t, key, val);
    t = tm;
    is_tab = is_table(t);
    if (is_tab) {
      if (const Value* v = vm.gc_.t_get(obj::gco2t(gc_value(t)), *key);
          v != nullptr) {
        vm.s(val) = *v;
        return v->tt;
      }
      // 缺席 → 继续链（参考 tagisempty 尾循环）
    }
  }
  vm.error("'__index' chain too long; possible loop");
}

inline void finishset(VM& vm, const Value* t0, const Value* key,
                      const Value* val) {
  const Value* t = t0;  // 指针：首迭代=原栈槽（varinfo 可追），后=元表字段
  bool is_tab = is_table(t);
  for (int loop = 0; loop < kMaxTagLoop; loop++) {
    const Value* tm;
    if (is_tab) {
      auto* h = obj::gco2t(gc_value(t));
      tm = gettm(vm, h->metatable, TmNewindex);
      if (tm == nullptr) {  // 无元方法：rawset（t_set 含 rehash/屏障）
        vm.gc_.t_set(h, *key, *val);
        return;
      }
    } else {
      tm = gettmbyobj(vm, t, TmNewindex);
      if (tm == nullptr) typeerror(vm, t, "index");
    }
    if (is_function(tm)) {
      call_tm(vm, tm, t, key, val);
      return;
    }
    t = tm;
    is_tab = is_table(t);
    if (is_tab &&
        vm.gc_.t_set_existing(obj::gco2t(gc_value(t)), *key, *val))
      return;  // 键已存在：rawset 完成（参考 luaH_pset HOK）
  }
  vm.error("'__newindex' chain too long; possible loop");
}

// ---------- 运行时原始算术（luaO_rawarith + intarith/numarith） ----------
inline std::int64_t shiftl(std::int64_t x, std::int64_t y) {  // luaV_shiftl
  if (y < 0) {
    if (y <= -64) return 0;
    return static_cast<std::int64_t>(static_cast<std::uint64_t>(x) >> -y);
  }
  if (y >= 64) return 0;
  return static_cast<std::int64_t>(static_cast<std::uint64_t>(x) << y);
}
inline std::int64_t int_arith_rt(VM& vm, int op, std::int64_t v1,
                                 std::int64_t v2) {
  const auto u = [](std::int64_t x) { return static_cast<std::uint64_t>(x); };
  const auto s = [](std::uint64_t x) { return static_cast<std::int64_t>(x); };
  switch (op) {
    case OpAdd: return s(u(v1) + u(v2));
    case OpSub: return s(u(v1) - u(v2));
    case OpMul: return s(u(v1) * u(v2));
    case OpMod: {
      if (v2 == 0) vm.error("attempt to perform 'n%0'");
      if (v2 == -1) return 0;
      const std::int64_t r = v1 % v2;
      return (r != 0 && (r ^ v2) < 0) ? r + v2 : r;
    }
    case OpIdiv: {
      if (v2 == 0) vm.error("attempt to divide by zero");
      if (v2 == -1) return s(0ULL - u(v1));
      std::int64_t q = v1 / v2;
      if ((v1 ^ v2) < 0 && v1 % v2 != 0) q -= 1;
      return q;
    }
    case OpBand: return v1 & v2;
    case OpBor: return v1 | v2;
    case OpBxor: return v1 ^ v2;
    case OpShl: return shiftl(v1, v2);
    case OpShr: return shiftl(v1, s(0ULL - u(v2)));
    case OpUnm: return s(0ULL - u(v1));
    case OpBnot: return ~v1;
    default: return 0;
  }
}
inline double num_arith_rt(VM& vm, int op, double v1, double v2) {
  (void)vm;  // 与 int_arith_rt 对称保留；float 算术不报错（参考 luaV_*f 不抛）
  switch (op) {
    case OpAdd: return v1 + v2;
    case OpSub: return v1 - v2;
    case OpMul: return v1 * v2;
    case OpDiv: return v1 / v2;
    case OpPow: return v2 == 2 ? v1 * v1 : std::pow(v1, v2);
    case OpIdiv: return std::floor(v1 / v2);
    case OpUnm: return -v1;
    case OpMod: {
      // luai_nummod（llimits.h:257）：fmod + 符号调整；**nan 不报错**
      // （参考 float mod 恒返回，`-2 % 0.0` = -nan）。整数除零才报 n%0。
      double m = std::fmod(v1, v2);
      if (m > 0 ? v2 < 0 : (m < 0 && v2 > 0)) m += v2;
      return m;
    }
    default: return 0;
  }
}

/// 整数算术里**没有边界情况的那一子集**，给 VM 一条"能被折叠成一条机器指令"的路。
///
/// 为什么需要它：`int_arith_rt` 带一个 14 路的 `switch (op)`，而调用点的 op 全是
/// 编译期常量（`op_arith(M::OpAdd)`）。理论上编译器该折掉，实际上那个函数体量大到
/// 内联器拒绝展开——**开了 ThinLTO 之后它仍占 `loop` 格 24% 的样本**，每条算术
/// 指令一次真 call + 一次间接跳。
///
/// **正确性由构造保证，不是由测试保证**：这里只搬"与 `int_arith_rt` 逐字同结果
/// 且不会报错"的分支；任何有边界的形状（除零、`v2 == -1`）一律 `return false`
/// 交回原实现，由原实现去 `vm.error`。所以这条不是"重写算术"，是"给编译器一份
/// 可折叠的表"。判据：`tools/perf/instr_audit.py`（两侧指令数逐格相等）+ 全部
/// 差分网（`./test.sh full`）。
inline bool int_arith_fast(int op, std::int64_t v1, std::int64_t v2,
                           std::int64_t* out) {
  const auto u = [](std::int64_t x) { return static_cast<std::uint64_t>(x); };
  const auto s = [](std::uint64_t x) { return static_cast<std::int64_t>(x); };
  switch (op) {
    case OpAdd:  *out = s(u(v1) + u(v2)); return true;
    case OpSub:  *out = s(u(v1) - u(v2)); return true;
    case OpMul:  *out = s(u(v1) * u(v2)); return true;
    case OpMod:
      // 除零要报错、`v2 == -1` 恒 0：两格都交回原实现（罕见形状，不为它付代码量）
      if (v2 == 0 || v2 == -1) return false;
      { const std::int64_t r = v1 % v2;
        *out = (r != 0 && (r ^ v2) < 0) ? r + v2 : r;
        return true; }
    case OpIdiv:
      if (v2 == 0 || v2 == -1) return false;
      { std::int64_t q = v1 / v2;
        if ((v1 ^ v2) < 0 && v1 % v2 != 0) q -= 1;
        *out = q;
        return true; }
    case OpBand: *out = v1 & v2; return true;
    case OpBor:  *out = v1 | v2; return true;
    case OpBxor: *out = v1 ^ v2; return true;
    case OpShl:  *out = shiftl(v1, v2); return true;
    case OpShr:  *out = shiftl(v1, s(0ULL - u(v2))); return true;
    case OpUnm:  *out = s(0ULL - u(v1)); return true;
    case OpBnot: *out = ~v1; return true;
    default:     return false;
  }
}

/// 同上，浮点子集。POW/IDIV/MOD 走 libm（`std::pow`/`std::floor`/`std::fmod`），
/// 折叠省不下调用成本，留在 `num_arith_rt` 里。
inline bool num_arith_fast(int op, double v1, double v2, double* out) {
  switch (op) {
    case OpAdd: *out = v1 + v2; return true;
    case OpSub: *out = v1 - v2; return true;
    case OpMul: *out = v1 * v2; return true;
    case OpDiv: *out = v1 / v2; return true;
    case OpUnm: *out = -v1; return true;
    default:    return false;
  }
}

/// luaO_rawarith：int/int → int；number/number → float；位运算走
/// tointegerns（整值浮点可）；DIV/POW 只走 float。失败返回 false
/// （调用方走元方法/报错）。
inline bool rawarith(VM& vm, int op, const Value* p1, const Value* p2,
                     Value* res) {
  switch (op) {
    case OpBand: case OpBor: case OpBxor: case OpShl: case OpShr: case OpBnot: {
      std::int64_t i1 = 0, i2 = 0;
      if (to_integer_ns(p1, &i1) && to_integer_ns(p2, &i2)) {
        set_int(res, int_arith_rt(vm, op, i1, i2));
        return true;
      }
      return false;
    }
    case OpDiv: case OpPow: {
      double n1 = 0, n2 = 0;
      if (to_number_ns(p1, &n1) && to_number_ns(p2, &n2)) {
        set_flt(res, num_arith_rt(vm, op, n1, n2));
        return true;
      }
      return false;
    }
    default: {
      if (is_integer(p1) && is_integer(p2)) {
        set_int(res, int_arith_rt(vm, op, p1->payload.i, p2->payload.i));
        return true;
      }
      double n1 = 0, n2 = 0;
      if (to_number_ns(p1, &n1) && to_number_ns(p2, &n2)) {
        set_flt(res, num_arith_rt(vm, op, n1, n2));
        return true;
      }
      return false;
    }
  }
}

// ---------- 字符串元表（lstrlib.c:259-342 移植） ----------
/// tonum（lstrlib.c:259）：数字直通；纯数值串全串转换
inline bool to_num_coerce(VM&, const Value* o, Value& out) {
  if (is_number(o)) {
    out = *o;
    return true;
  }
  if (is_string(o)) {
    // 判据是**整串吃完**：参考两处同一个形状——`l_strton`（lvm.c:99）比
    // `luaO_str2num(...) == stlen + 1`，string.rep 的 `tonum`（lstrlib.c:265-269）
    // 比 `lua_stringtonumber(L, s) == len + 1`，两个 len 都是 Lua 串全长。
    // 只判 `*e == '\0'` 会把 "3\0" 收下来（TString 恒 NUL 尾，但内嵌
    // NUL 时那个 NUL 不在末尾）。
    const obj::TString* ts = obj::gco2ts(gc_value(o));  // TString 恒 NUL 尾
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

/// trymt（lstrlib.c:277）：第二操作数的同名元方法；否则
/// "attempt to add a 'string' with a 'table'"（luaL_error 带位置前缀）
inline void trymt(VM& vm, int base, std::string_view mtname, int op) {
  vm.top() = base + 2;  // lua_settop(L, 2)：回到原始两参数
  const Value* a2 = &vm.s(base + 1);
  const Value* tm =
      is_string(a2) ? nullptr : gettmbyobj(vm, a2, (op - OpAdd) + TmAdd);
  if (tm == nullptr)
    vm.error(std::string("attempt to ").append(mtname.substr(2)) + " a '" +
             std::string(vm.typename_of(vm.s(base).tt)) + "' with a '" +
             std::string(vm.typename_of(vm.s(base + 1).tt)) + "'",
             /*skip=*/1);  // luaL_error level 1：位置取调用方 Lua 帧
  const Value tmv = *tm;
  vm.ensure(vm.top() + 1);
  for (int p = vm.top(); p > base; p--) vm.s(p) = vm.s(p - 1);  // lua_insert
  vm.s(base) = tmv;
  vm.call(base, 2, 1);  // 结果落 base
}

/// __add..__unm 的 C 元方法（lstrlib.c arith/arith_*）：上值 0=Op 编号，
/// 上值 1="__add" 名
inline int str_arith(VM& vm, int base, int narg) {
  (void)narg;
  const auto* cl = state::cl_value(&vm.s(base - 1));
  const int op = static_cast<int>(cl->upvalues[0].payload.i);
  const std::string_view mtname = vm.string_view_of(cl->upvalues[1]);
  Value n1, n2;
  if (to_num_coerce(vm, &vm.s(base), n1) &&
      to_num_coerce(vm, &vm.s(base + 1), n2)) {
    Value res;
    if (!rawarith(vm, op, &n1, &n2, &res)) {
      // luaO_arith 失败 → trybinTM（lua.h 事件映射）
      trybin_tm(vm, &n1, &n2, base, (op - OpAdd) + TmAdd);
      res = vm.s(base);
    }
    vm.s(base) = res;
    return 1;
  }
  trymt(vm, base, mtname, op);
  return 1;
}

/// 装配（luaT_init + luaopen_string 元表部分；__index=string 库随 M6）
/// 锚点：`sm` 从 `new_table` 到 `vm.mt[...] = sm` 之间只活在 C++ 局部里，而
/// 中间有 8×2 次 intern 和 8 次闭包分配——每一次都是紧急回收的入口。参考不给
/// 它设锚，是因为参考 `lua_createtable` 一建好就压在 Lua 栈上（栈即根）；
/// 本侧建表返回裸指针，同一格窗口得靠锚点表盖（缺口 ② 的同一机制）。
inline void init(VM& vm) {
  for (int i = 0; i < TmN; i++) vm.tmname[i] = vm.intern(kTmName[i]);
  obj::Table* sm = vm.gc_.new_table(0, 8);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(sm));
  static constexpr struct { std::string_view name; int op; } kArith[] = {
      {"__add", OpAdd}, {"__sub", OpSub},   {"__mul", OpMul},
      {"__mod", OpMod}, {"__pow", OpPow},   {"__div", OpDiv},
      {"__idiv", OpIdiv}, {"__unm", OpUnm}};
  for (const auto& a : kArith) {
    // 顺序同 adjustvarargs 那条：**先把要 intern 的串都 intern 完**，再建闭包。
    // 反过来（建闭包 → intern 键）就有一段"闭包只活在局部 Value 里、而 intern
    // 是可失败分配"的窗口。
    Value ups[2];
    set_int(&ups[0], a.op);
    vm.set_str(&ups[1], a.name);
    Value k;
    vm.set_str(&k, a.name);
    Value f;
    state::set_closure(&f, vm.new_c_closure(str_arith, {ups, 2}));
    vm.gc_.t_set(sm, k, f);
    vm.gc_.stress_only_point();  // 证明 sm 那条锚承重（见 init 的注释）
  }
  // M5a 占位：字符串字段访问返回 nil（参考经 __index=string 库，非方法名
  // 恒 nil）。空表使 "s".foo → nil 而非报错，贴参考对非方法字段的语义。
  // M6 落地 string 库后，此处 __index 换成真 string 表（含 len/rep/... 方法）。
  {
    Value k;
    vm.set_str(&k, "__index");
    Value idx;
    set_gc(&idx, reinterpret_cast<GCObject*>(vm.gc_.new_table(0, 0)));
    vm.gc_.t_set(sm, k, idx);
  }
  vm.mt[tt::TSTRING] = sm;  // 挂上根（mark_roots_vm 扫 vm.mt）
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(sm));
}

}  // namespace lua::ltm

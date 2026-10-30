// lstate.h/lstate.c + ldo.c 的运行时核心（M5a）：VM 状态、调用信息、
// 错误机制、上值/闭包工厂。
//
// 与参考的结构差异（宪法落点）：
//   * 栈 = std::vector<Value>，一切按**索引**（宪法 3 铁律）：栈可
//     resize 搬移，CallInfo/UpVal/错误载荷全存索引，无 savestack/
//     restorestack 杂技；
//   * CI 链 = std::deque（数据，不是原生栈帧）：Lua→Lua 调用是循环
//     （递归 O(1) 原生栈），C 函数再入 VM 才用 C++ 递归（c_calls 计
//     数对应 LUAI_MAXCCALLS）；
//   * 错误双通道（宪法 4）：Raise 只用于"抛"，循环边界转 pending 值，
//     展开是显式状态机（lua.vm）；pcall = C 函数 try/catch（对应参考
//     luaD_pcall 的 setjmp 边界）；
//   * 调用机制（precall/poscall/execute）实现在 lua.vm——模块环
//     （state→vm→ltm→state）用 call_fn/tryfunc_fn 函数指针在装配期
//     接通（参考靠头文件互含的 C 版等价物）。
module;
#include <cstdint>
#include <deque>
#include <expected>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

export module lua.state;

import lua.core;
import lua.err;
import lua.obj;
import lua.proto;
import lua.gc;

// lfunc.c（闭包/上值）并入本模块：CFn 与 VM 同处一个模块，
// state→func→state 的模块环就此消解（参考靠 C 头文件互含）。
export namespace lua::state {

using proto::Proto;
using proto::Instruction;

struct VM;  // 前置（本模块内定义；CFn 参数用）

/// 运行时 Proto（M5a）：编译器 Proto 的只读包装 + **interned 常量**
/// （Constant::Str → TString*，加载期一次转换；参考在 undump/parse 期
/// 完成同一件事）。code/lineinfo/调试信息经 src 访问。
struct RProto {
  const proto::Proto* src = nullptr;
  std::vector<Value> k;
  std::vector<const RProto*> p;
};

// 对象头 tt（lobject.h）：LUA_TUPVAL = LUA_NUMTYPES = 9；
// 函数三变体 VLCL/VLCF/VCCL = variant(TFUNCTION, 0/1/2)。
inline constexpr std::uint8_t kTtUpval = tt::variant(9, 0);
inline constexpr std::uint8_t kTtLCL = tt::variant(tt::TFUNCTION, 0);
inline constexpr std::uint8_t kTtLCF = tt::variant(tt::TFUNCTION, 1);
inline constexpr std::uint8_t kTtCCL = tt::variant(tt::TFUNCTION, 2);

/// C 函数（lua_CFunction 的方言形态）：结果写 stack[base..)，返回个数；
/// 可再入 VM；可抛 Raise（= luaD_throw）；不可 yield（宪法 5：普通函数
/// 指针，类型系统保证）。
using CFn = int (*)(VM& vm, int base, int narg);

/// 被 yield 打断后的续延（参考 lua_KFunction）：err=false 表示被打断的调用
/// 已正常返回、结果在 [base, top)；err=true 表示以错误收尾、错误值在 base。
/// 返回本帧交出的结果数（写回 [base, ...)）。
using CCont = int (*)(VM& vm, int base, int narg, bool err);

/// 上值（lobject.h UpVal）：开态 p_slot = 栈槽索引（值在 VM 栈上，天然
/// 共享）；闭态值自持。与参考差异：参考用指针别名 v.p ↔ 栈槽；本侧持
/// **索引**，免疫栈搬移（宪法 3），无需 adjustupval 杂技。open 链由 VM
/// 按槽升序维护（参考按地址降序——同构，方向差异不外露）。
/// M5a 非 GC：marked 恒 BLACK（收集器视其不可回收，只泄漏不悬垂），
/// 闭环回收随 M5b GC 接线。
struct Thread;

struct UpVal {
  std::uint8_t tt = kTtUpval;
  std::uint8_t marked = color::BLACK;
  Thread* owner = nullptr;  // 开态：槽位所属线程（协程切换后仍指向正确栈）
  int p_slot = -1;          // 开态：该线程栈的槽索引
  bool closed = false;
  Value value{};            // 闭态值（开态不用）
  bool is_open() const { return !closed; }
};

/// 闭包（lobject.h Closure 的扁平化）：Lua 闭包持 Proto + UpVal*；
/// C 闭包持 CFn + 值上值。轻 C 函数不建对象（指针直接存 Value）。
struct Closure {
  std::uint8_t tt = kTtLCL;
  std::uint8_t marked = color::BLACK;  // M5a：恒黑
  std::uint8_t nup = 0;
  const RProto* p = nullptr;  // Lua 闭包
  std::vector<UpVal*> upvals;
  CFn f = nullptr;            // C 闭包
  std::vector<Value> upvalues;

  Closure(const RProto* proto, std::size_t n) : tt(kTtLCL) {
    p = proto;
    nup = static_cast<std::uint8_t>(n);
    upvals.assign(n, nullptr);
  }
  Closure(CFn fn, std::size_t n) : tt(kTtCCL) {
    f = fn;
    nup = static_cast<std::uint8_t>(n);
    upvalues.assign(n, Value{});
  }
  bool is_lua() const { return tt == kTtLCL; }
};

inline bool is_lclosure(const Value* o) { return o->tt == tt::ctb(kTtLCL); }
inline bool is_cclosure(const Value* o) { return o->tt == tt::ctb(kTtCCL); }
inline bool is_lcfunction(const Value* o) { return o->tt == tt::ctb(kTtLCF); }
inline bool is_function(const Value* o) {
  return tt::novariant(o->tt) == tt::TFUNCTION;
}
inline Closure* cl_value(const Value* o) {
  return static_cast<Closure*>(const_cast<void*>(o->payload.p));
}
inline CFn f_value(const Value* o) {  // 轻 C 函数指针存 payload.p
  return reinterpret_cast<CFn>(const_cast<void*>(o->payload.p));
}

/// setclLvalue / setclCvalue / setfvalue（lobject.h）
inline void set_closure(Value* o, Closure* cl) {
  o->payload.p = cl;
  o->tt = tt::ctb(cl->tt);
}
inline void set_cfunction(Value* o, CFn f) {
  o->payload.p = reinterpret_cast<void*>(f);
  o->tt = tt::ctb(kTtLCF);
}

/// luaF_closeupval（level 及以上全部关闭）：值从栈槽拷贝——getter 由
/// 调用方给出。返回关闭个数。
template <class Getter>
inline int do_close_upvals(std::vector<UpVal*>& open, int level, Getter&& get) {
  int n = 0;
  while (!open.empty() && open.back()->p_slot >= level) {
    UpVal* uv = open.back();
    uv->value = get(uv->p_slot);
    uv->closed = true;
    open.pop_back();
    ++n;
  }
  return n;
}

inline constexpr int kMultRet = -1;     // LUA_MULTRET
inline constexpr int kMaxStack = 1 << 20;  // 参考 LUA_MAXSTACK（超限报 "stack overflow"）
inline constexpr int kMaxCCalls = 200;  // LUAI_MAXCCALLS（"C stack overflow"）

/// 调用信息（lstate.h CallInfo 的数据化）：全部是索引/值，可搬移。
struct CallInfo {
  int func = 0;              // 函数值所在槽（VARARGPREP 后可右移）
  int base = 0;              // 寄存器 0 = func + 1
  int top = 0;               // 帧顶 = func + 1 + maxstacksize
  int nresults = 0;          // 调用方要的结果数；kMultRet = 全收
  const RProto* p = nullptr;  // nullptr = C 帧
  CFn cf = nullptr;           // C 帧的函数
  std::uint32_t pc = 0;      // 下一条指令（参考 savedpc 同款语义）
  int nextraargs = 0;        // VAHID 隐藏实参数（u.l.nextraargs）
  bool is_c = false;
  bool fresh = false;        // CIST_FRESH：宿主边界
  /// 本帧卡在"关闭 tbc"中（参考 CIST_CLSRET），>= 0 = 待关清单的下界。
  /// 关键：tbclist **本身就是待关清单**（close_tbc 逐条弹出），`__close` 里
  /// yield 展开时销毁的只是 close_tbc 的 C++ 循环状态，清单还在——所以"续关"
  /// 天然可重入，重入本帧时先续关、再补做被推迟的动作（M5c-2 Stage 3）。
  int close_level = -1;
  int ret_ra = 0;   // 被推迟的 RETURN：结果落点槽
  int ret_n = -1;   // >= 0：关完要补做 poscall；-1：关完继续执行下一条指令
  int ret_np1 = 0;  // RETURN 的 nparams1；func 右移**必须在关闭之后**做
  /// 被 yield 穿过的保护调用续延（参考 ci->u.c.k + CIST_YPCALL）。
  /// **非空即"本帧待收尾"**：它的 C++ try/catch 帧已随 yield 解退，保护点
  /// 从此由 CI 链上的数据承担（execute 的错误展开据此 findpcall 收口）。
  CCont cont = nullptr;
  bool cont_err = false;     // 续延以错误路径收尾（参考 finishpcallk 的 status）
  /// 收口阶段（关掉被弹掉帧的 <close>）被 `__close` 里的 yield 打断时的
  /// 错误值。**必须存这儿不能存栈上**：它得放在待关变量之上才不被 __close
  /// 踩掉，而那个位置在 top 之上，恢复后随便一次 push 就冲掉了。
  Value cont_errval{};
};

/// 展开状态 = 显式数据，跨 yield 存活（spike S4/S5 形态）。
struct PendingErr {
  int value_slot;
  DeoptReason reason;
};

/// 一个执行上下文（参考 lua_State 的"线程"部分——**不是 OS 线程**，
/// 单 OS 线程 cooperative 协程）。每个协程持一份；VM 用 cur 指向当前
/// 活跃者，resume/yield 只切 cur 指针（main 的数据在协程运行期不动）。
/// 共享态（GC/globals/元表/对象存储）在 VM，不在此。
struct Thread {
  std::vector<Value> stack{std::size_t(256)};  // 参考初始 stacksize
  std::deque<CallInfo> cis;                    // 调用链（数据，非原生栈帧）
  int top = 0;                                 // 栈顶（索引）
  std::optional<PendingErr> pending;           // 展开中待处理的错误
  std::vector<UpVal*> openupvals;              // 开态上值，按槽升序
  std::vector<int> tbclist;                    // <close> 槽索引，升序
  /// 本线程上"挂着续延的保护帧"条数（CallInfo::cont 非空者）。错误展开时
  /// 据此决定要不要扫 CI 链找收口点：为 0 直接跳过，否则深递归的逐帧弹栈
  /// 会退化成 O(n²)（V15 实测 208 秒）。
  int n_cont = 0;
};

/// 开态上值的值引用：**始终按所属线程的栈**解析（vm.s() 走 cur，协程里
/// 读别的线程的上值会读错栈——参考用 TValue* 天然无此问题，索引世界需带
/// owner）。闭态则指向 uv->value。对应参考 UpVal 的 u.v / u.open.next 二态。
inline Value& uv_ref(UpVal* uv) {
  return uv->closed ? uv->value
                    : uv->owner->stack[static_cast<std::size_t>(uv->p_slot)];
}
inline const Value& uv_ref(const UpVal* uv) {
  return uv->closed ? uv->value
                    : uv->owner->stack[static_cast<std::size_t>(uv->p_slot)];
}

/// 协程状态（coroutine.status 的字符串源）。"normal"（它 resume 了我）不
/// 单独建模：它是 status==Running 且非当前 cur，由 c_status 推导。
enum class CoStatus : std::uint8_t {
  Suspend,  // 未启动或已 yield（可 resume）
  Running,  // 正在执行链上（当前 cur，或 resume 了 cur 的调用者=normal）
  Dead,     // 结束或出错
};

/// 一个协程 = 一份 Thread + 状态 + 待跑的 body。M5c-1：非 GC（存 VM
/// deque，只泄漏不悬垂）；GC 接线随 M5b-2。tt 用 VTHREAD（参考 LUA_TTHREAD）。
struct Coroutine {
  std::uint8_t tt = tt::ctb(tt::VTHREAD);  // 值 tag（payload.p 指此）
  Thread thread;
  CoStatus status = CoStatus::Suspend;
  bool started = false;
  Value body{};           // 首次 resume 调的函数
  std::size_t entry = 0;  // 本协程 execute 的 cis 基（resume 重入用）
  int yield_base = 0;     // 挂起处 yield 的实参槽（尾调用不推 CI，故须记）
  /// 因错误而死的记录：参考 lua_closethread 把 L->status 透传给
  /// luaD_closeprotected，所以 close() 一个"错死"的协程会返回
  /// (false, 原错误值)——即使 tbclist 早已在错误展开时清空（实测 k02）。
  bool errored = false;
  Value err{};
};

inline Coroutine* co_value(const Value* o) {
  return static_cast<Coroutine*>(const_cast<void*>(o->payload.p));
}
inline bool is_thread(const Value* o) { return o->tt == tt::ctb(tt::VTHREAD); }
inline void set_thread(Value* o, Coroutine* co) {
  o->payload.p = co;
  o->tt = tt::ctb(tt::VTHREAD);
}

/// 当前活跃 VM（Collector::error_fn 回调找回 VM 用——error_fn 签名
/// 只有 Collector&；M5a 单线程单活跃 VM，lua.vm::setup 置位）
inline thread_local VM* current_vm = nullptr;

/// 一个 VM = global_State + 主线程（M5e 协程线程共享 GlobalState 部分）。
struct VM {
  explicit VM(gc::Collector& g) : gc_(g) {}

  gc::Collector& gc_;
  // ---- 执行上下文（当前活跃协程 + main；main 也是协程对象，
  //      coroutine.running/status 才需要它是个 thread 值） ----
  Coroutine main_co;
  Coroutine* cur = &main_co;
  // ---- 全局状态（global_State，所有线程共享） ----
  obj::Table* globals = nullptr;  // _ENV 表
  obj::Table* mt[16] = {};        // G->mt[ttype]（ltm 装配）
  obj::TString* tmname[32] = {};  // G->tmname（luaT_init 驻留，前 25 项）
  // ---- M5a 非 GC 对象存储（见 lua.func 文件头） ----
  std::deque<UpVal> upval_store;
  std::deque<Closure> closure_store;
  std::deque<Coroutine> coroutine_store;       // M5c 协程对象（非 GC，泄漏）
  std::vector<std::unique_ptr<Proto>> protos;  // loader 产物所有权
  std::deque<RProto> rprotos;                  // 运行时 Proto 存储
  int c_calls = 0;                 // LUAI_MAXCCALLS 计数
  // ---- 装配钩子（模块环断点） ----
  int (*call_fn)(VM& vm, int func, int narg, int nresults) = nullptr;  // lua.vm
  void (*tryfunc_fn)(VM& vm, int func) = nullptr;                      // lua.ltm
  int (*closeprotected_fn)(VM& vm, int boundary,
                           int err_slot) = nullptr;  // lua.ltm：pcall 边界关 tbc

  // ---------- 当前线程访问器（per-协程状态经 cur） ----------
  std::vector<Value>& stack() { return cur->thread.stack; }
  std::deque<CallInfo>& cis() { return cur->thread.cis; }
  int& top() { return cur->thread.top; }
  std::optional<PendingErr>& pending() { return cur->thread.pending; }
  std::vector<UpVal*>& openupvals() { return cur->thread.openupvals; }
  std::vector<int>& tbclist() { return cur->thread.tbclist; }

  /// 装/卸"被 yield 穿过的保护帧"续延的唯一入口（维护 n_cont 不变式，
  /// 错误展开靠它做 O(1) 判定，见 Thread::n_cont）。
  void arm_cont(CallInfo& ci, CCont k) {
    ci.cont = k;
    ++cur->thread.n_cont;
  }
  void disarm_cont(CallInfo& ci) {
    if (ci.cont != nullptr) {
      ci.cont = nullptr;
      --cur->thread.n_cont;
    }
  }

  // ---------- 栈原语 ----------
  Value& s(int i) { return cur->thread.stack[static_cast<std::size_t>(i)]; }
  const Value& s(int i) const { return cur->thread.stack[static_cast<std::size_t>(i)]; }
  /// luaD_growstack：只增不减；越限报 "stack overflow"（参考 MAXSTACK）
  void ensure(int n) {
    if (n > static_cast<int>(cur->thread.stack.size())) {
      if (n > kMaxStack) error("stack overflow");
      int ns = static_cast<int>(cur->thread.stack.size());
      while (ns < n) ns *= 2;
      cur->thread.stack.resize(static_cast<std::size_t>(ns));  // 索引免疫搬移（宪法 3）
    }
  }
  void push(const Value& v) {
    ensure(cur->thread.top + 1);
    s(cur->thread.top++) = v;
  }

  // ---------- 错误（lerr/ldebug 接线） ----------
  /// luaG_runerror：intern("source:line: msg") → 压栈 → Raise（seterrorobj
  /// 模式：抛出前错误值必须已在栈上）。行号 0-based（方言）。
  /// skip=1：位置取调用点（C 库函数的 luaL_error level 1）；见 pos_prefix。
  [[noreturn]] void error(std::string msg, int skip = 0) {
    const std::string pre = pos_prefix(skip);
    obj::TString* ts = gc_.new_string(pre.empty() ? msg : pre + msg);
    Value v;
    set_gc(&v, reinterpret_cast<GCObject*>(ts));
    push(v);
    throw Raise{SlotIndex{cur->thread.top - 1}, DeoptReason::Error};
  }
  /// lua_error：把一个**已存在**的值作为错误抛出（参考 wrap 的 raise 路径）。
  /// 抛出前错误值必须在栈上（seterrorobj 模式）。
  [[noreturn]] void raise_value(const Value& v) {
    push(v);
    throw Raise{SlotIndex{cur->thread.top - 1}, DeoptReason::Error};
  }
  /// 无位置前缀（OOM 等，参考 memerrmsg 形态）
  [[noreturn]] void error_plain(std::string msg) {
    obj::TString* ts = gc_.new_string(msg);
    Value v;
    set_gc(&v, reinterpret_cast<GCObject*>(ts));
    push(v);
    throw Raise{SlotIndex{cur->thread.top - 1}, DeoptReason::Error};
  }
  /// luaG_addinfo 的方言版："source:line: "。参考只对 **level-1 帧**加前缀
  /// （luaL_where / luaG_runerror 的 where(L,1)）：该帧是 C 帧或无行信息则
  /// 不加。行号 0-based（方言）。
  /// skip=0：当前帧（VM 内部报错）；skip=1：C 函数报错取调用点。
  std::string pos_prefix(int skip = 0) const {
    const auto& c = cur->thread.cis;
    if (static_cast<int>(c.size()) <= skip) return {};
    const CallInfo& target = c[c.size() - 1 - static_cast<std::size_t>(skip)];
    if (target.is_c || target.p == nullptr) return {};
    const int line =
        proto::get_func_line(*target.p->src, static_cast<int>(target.pc) - 1);
    if (line < 0) return {};  // 方言哨兵：无行信息不加前缀
    return chunkid(*target.p->src) + ":" + std::to_string(line) + ": ";
  }
  /// luaO_chunkid（lobject.c:530）简化：@file→file；=name→name；
  /// 其余 "(string)前49字符"。LUA_IDSIZE=60。
  static std::string chunkid(const Proto& p) {
    if (!p.source) return "=?";
    const std::string& src = *p.source;
    if (src.empty()) return "(string)";
    if (src[0] == '@' || src[0] == '=') return src.substr(1);
    if (src.size() <= 49) return "(string)" + src;
    return "(string)" + src.substr(0, 49) + "...";
  }

  // ---------- 类型名（luaO_typename / luaT_objtypename） ----------
  static std::string_view typename_of(std::uint8_t t) {
    switch (tt::novariant(t)) {
      case tt::TNIL: return "nil";
      case tt::TBOOLEAN: return "boolean";
      case tt::TLIGHTUSERDATA: return "userdata";
      case tt::TNUMBER: return "number";
      case tt::TSTRING: return "string";
      case tt::TTABLE: return "table";
      case tt::TFUNCTION: return "function";
      case tt::TUSERDATA: return "userdata";
      case tt::TTHREAD: return "thread";
      default: return "no value";  // LUA_TUPVAL 等内部类型不外露
    }
  }
  /// luaT_objtypename：元表 __name 优先（"attempt to call a X value" 的 X）
  std::string objtypename(const Value& o) {
    obj::Table* m = metatable_of(o);
    if (m != nullptr) {
      Value k;
      set_gc(&k, reinterpret_cast<GCObject*>(gc_.new_string("__name")));
      if (const Value* n = gc_.t_get(m, k); n != nullptr && is_string(n))
        return std::string(string_view_of(*n));
    }
    return std::string(typename_of(o.tt));
  }
  obj::Table* metatable_of(const Value& o) {
    switch (tt::novariant(o.tt)) {
      case tt::TTABLE: return obj::gco2t(gc_value(&o))->metatable;
      case tt::TSTRING: return mt[tt::TSTRING];  // 字符串共享元表
      default: return mt[tt::novariant(o.tt)];
    }
  }

  // ---------- 字符串值 ----------
  obj::TString* intern(std::string_view s) { return gc_.new_string(s); }
  static std::string_view string_view_of(const Value& o) {
    return obj::gco2ts(gc_value(&o))->view();
  }
  void set_str(Value* o, std::string_view s) {
    set_gc(o, reinterpret_cast<GCObject*>(gc_.new_string(s)));
  }

  // ---------- 闭包/上值工厂（luaF_new*closure / luaF_findupval） ----------
  Closure* new_lua_closure(const RProto* p) {
    closure_store.emplace_back(p, p->src->upvalues.size());
    return &closure_store.back();
  }
  Closure* new_c_closure(CFn f, std::span<const Value> ups) {
    closure_store.emplace_back(f, ups.size());
    Closure* cl = &closure_store.back();
    for (std::size_t i = 0; i < ups.size(); i++) cl->upvalues[i] = ups[i];
    return cl;
  }
  /// luaF_findupval：同槽复用；分配归 VM（M5a 非 GC）
  UpVal* find_upval(int slot) {
    for (UpVal* uv : cur->thread.openupvals)
      if (uv->p_slot == slot) return uv;
    upval_store.emplace_back();
    UpVal* uv = &upval_store.back();
    uv->owner = &cur->thread;
    uv->p_slot = slot;
    auto pos = cur->thread.openupvals.begin();
    while (pos != cur->thread.openupvals.end() && (*pos)->p_slot < slot) ++pos;
    cur->thread.openupvals.insert(pos, uv);
    return uv;
  }
  /// luaF_closeupval：level 及以上全部关闭（值从栈槽拷贝）
  int close_upvals(int level) {
    return do_close_upvals(cur->thread.openupvals, level,
                           [this](int sl) { return s(sl); });
  }

  // ---------- 调用（luaD_call / luaD_pcall 形态） ----------
  /// C 调用深度守卫（参考 nCcalls + LUAI_MAXCCALLS）。**协程续跑也算一级**：
  /// yield 抛出会解退 call() 的守卫（原生帧确实没了），但 resume 续跑是新的
  /// 嵌套 C 级入口，不计数就会让"嵌套 resume 链"逃逸限深、直接打爆原生栈。
  struct CCallGuard {
    VM& v;
    explicit CCallGuard(VM& vm) : v(vm) {
      if (++v.c_calls > kMaxCCalls) {
        --v.c_calls;
        v.error("C stack overflow");
      }
    }
    CCallGuard(const CCallGuard&) = delete;
    CCallGuard& operator=(const CCallGuard&) = delete;
    ~CCallGuard() { --v.c_calls; }
  };

  /// 调 func 槽的函数（实参在 func+1..func+narg）：结果落 func..，
  /// 返回结果数。C 函数/宿主再入用（C++ 递归，c_calls 限深）。
  int call(int func, int narg, int nresults) {
    CCallGuard guard{*this};
    return call_fn(*this, func, narg, nresults);
  }
  /// 保护调用（宪法 4 的转换点之一）：Raise → Expected::error。
  /// = luaD_pcall 边界：错误展开时先跑本范围内 <close> 的 __close
  /// （closeprotected_fn，lua.ltm），__close 再报错则换错误续关。
  /// self（调用方的 CI）非空时：若 `__close` 里的 yield 打断了收口关闭，就把
  /// 待关状态记在 self 上（close_level + cont_errval），execute 重入本帧续关。
  /// 错误值**必须搬离栈**：它住在 top 之上，恢复后随便一次 push 就冲掉。
  Expected<void> try_call(int func, int narg, int nresults,
                          CallInfo* self = nullptr) {
    try {
      call(func, narg, nresults);
      return {};
    } catch (const Raise& r) {
      // yield 穿过本保护点：不转错误、不跑 closeprotected，原样上抛给
      // resume；调用方（pcall）负责把续延挂到自己 CI 上待收尾（M5c-2）。
      if (raw_unwind(r.reason)) throw;
      int eslot = static_cast<int>(r.err_value.raw());
      if (self != nullptr) {
        self->close_level = func;  // 待关下界
        self->cont_errval = s(eslot);
      }
      try {
        if (closeprotected_fn != nullptr)
          eslot = closeprotected_fn(*this, func, eslot);
      } catch (const Raise& r2) {
        if (raw_unwind(r2.reason)) throw;  // 收口被打断：状态留在 self 上
        eslot = static_cast<int>(r2.err_value.raw());
      }
      if (self != nullptr) self->close_level = -1;
      return std::unexpected(Error{SlotIndex{eslot}, r.reason});
    }
  }
};

}  // namespace lua::state

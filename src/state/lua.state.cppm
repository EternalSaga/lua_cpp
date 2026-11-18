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
#include <algorithm>
#include <cassert>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <expected>
#include <format>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <set>
#include <string_view>
#include <typeindex>
#include <unordered_map>
#include <utility>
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

/// 外部字段访问的内联缓存（每个 Proto 的每条指令一格，惰性分配）。
///
/// 为什么存**值副本**而不是 `FieldInfo*`：`extern_types` / `fields` 是
/// vector，注册期继续追加会把元素搬走；缓存只保存 offset/kind/type_id，
/// 并用 `VM::extern_revision` 在注册表变化时整体失效。
///
/// `site` 是**指令下标**（不是 `pc`）：`GETFIELD` / `GETTABUP` / `SETFIELD` /
/// `SETTABUP` 的键都是常量，所以一个访问点只需要记住一种类型。类型切换时
/// 直接覆盖（单态缓存）；交替出现两种类型会来回 miss，但不会错——miss 走
/// 通用路径。
struct ExternFieldCache {
  std::uint32_t revision = 0;  ///< 填缓存时的 `VM::extern_revision`
  std::uint32_t type_id = 0;   ///< 接收者的外部类型 id
  std::uint32_t offset = 0;    ///< 字段在宿主对象里的字节偏移
  std::uint32_t aux = 0;       ///< kind == Extern 时字段自身的类型 id
  std::uint32_t nbytes = 0;    ///< 字段字节数（>16 的 boxed 字段不进缓存）
  std::uint8_t kind = 0;       ///< `FieldInfo::Kind`
  bool valid = false;
};

/// 运行时 Proto（M5a）：编译器 Proto 的只读包装 + **interned 常量**
/// （Constant::Str → TString*，加载期一次转换；参考在 undump/parse 期
/// 完成同一件事）。code/lineinfo/调试信息经 src 访问。
/// M5b-2a：可回收（lobject.h Proto 是 GCObject，LUA_VPROTO）。常量表里的串
/// 只有把 proto 本身纳入 GC 才有人标——否则"串只被常量表引用"这一格必悬垂。
struct RProto : GCObject {
  GCObject* gclist = nullptr;       ///< 灰名单链接（lgc.c getgclist）
  const proto::Proto* src = nullptr;
  std::vector<Value> k;
  std::vector<const RProto*> p;
  /// 外部字段访问的内联缓存：首次碰到外部字段时按 `src->code.size()`
  /// 惰性分配。`mutable` 是因为执行路径拿到的是 `const RProto*`，而缓存
  /// 本来就是"执行期学习"的状态。
  mutable std::vector<ExternFieldCache> extern_cache;
};

// 对象头 tt：值挪到 lua.core（收集器要按 tt 分发，却不能 import 本模块）。
// 保留旧名，语义不变：LUA_TUPVAL = LUA_NUMTYPES = 9；
// 函数三变体 VLCL/VLCF/VCCL = variant(TFUNCTION, 0/1/2)。
inline constexpr std::uint8_t kTtUpval = tt::VUPVAL;
inline constexpr std::uint8_t kTtProto = tt::VPROTO;
inline constexpr std::uint8_t kTtLCL = tt::VLCL;
inline constexpr std::uint8_t kTtLCF = tt::VLCF;
inline constexpr std::uint8_t kTtCCL = tt::VCCL;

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
/// M5b-2a 纳入 GC：开态恒灰、闭态恒黑（lgc.c reallymarkobject:352），
/// 所以它**没有 gclist 字段**——参考的 UpVal 也没有（lobject.h:680）：
/// 灰≠在灰名单上，开态上值由所属线程遍历，不入任何链。
struct Thread;

struct UpVal : GCObject {
  Thread* owner = nullptr;  // 开态：槽位所属线程（协程切换后仍指向正确栈）
  int p_slot = -1;          // 开态：该线程栈的槽索引
  bool closed = false;
  Value value{};            // 闭态值（开态不用）
  bool is_open() const { return !closed; }
};

/// 闭包（lobject.h Closure 的扁平化）：Lua 闭包持 Proto + UpVal*；
/// C 闭包持 CFn + 值上值。轻 C 函数不建对象（指针直接存 Value）。
/// M5b-2a 纳入 GC（LUA_VLCL/LUA_VCCL）。头字段顺序照抄 ClosureHeader
/// （lobject.h:698：CommonHeader + nupvalues + gclist）。tt 由分配器
/// （Collector::link_object）写，构造器不碰——placement new 会覆盖它。
/// 与参考的尺寸差异（只影响 GC 步长按量计费，不影响行为）：参考把 upvals
/// 做成柔性数组、objsize 连它一起算；本侧用 vector，堆块另计。
struct Closure : GCObject {
  std::uint8_t nup = 0;
  GCObject* gclist = nullptr;
  const RProto* p = nullptr;  // Lua 闭包
  std::vector<UpVal*> upvals;
  CFn f = nullptr;            // C 闭包
  std::vector<Value> upvalues;

  Closure(const RProto* proto, std::size_t n) {
    p = proto;
    nup = static_cast<std::uint8_t>(n);
    upvals.assign(n, nullptr);
  }
  Closure(CFn fn, std::size_t n) {
    f = fn;
    nup = static_cast<std::uint8_t>(n);
    upvalues.assign(n, Value{});
  }
  bool is_lua() const { return tt == kTtLCL; }
};

inline bool is_lclosure(const Value* o) { return o->tt == tt::ctb(kTtLCL); }
inline bool is_cclosure(const Value* o) { return o->tt == tt::ctb(kTtCCL); }
/// 轻 C 函数值**不带 collectable 位**（lobject.h:668 的 setfvalue 用裸
/// LUA_VLCF，对比 setthvalue 的 ctb(LUA_VTHREAD)）：payload.f 是宿主函数指针，
/// 不是 GCObject*。M5a 误加了 ctb，M5b-2a 接上标记路径后立刻变成"把函数指针
/// 当对象去标"——GC 抓到的第一个真 bug。
inline bool is_lcfunction(const Value* o) { return o->tt == kTtLCF; }
inline bool is_function(const Value* o) {
  return tt::novariant(o->tt) == tt::TFUNCTION;
}
/// 外部值（FFI 的聚合体/借用/boxed/owned/shared）。字段访问的快路径
/// 只对这几类生效；表/字符串/其他带元表的值仍走通用路径。
inline bool is_extern_value(const Value& o) {
  switch (o.tt) {
    case tt::VEXTERN_AGG:
    case tt::VEXTERN_BORROW:
    case tt::VEXTERN_BOX:
    case tt::VEXTERN_OWNED:
    case tt::VEXTERN_SHARED: return true;
    default: return false;
  }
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
  o->tt = kTtLCF;  // 不带 ctb，理由见 is_lcfunction
}

/// luaF_closeupval（level 及以上全部关闭）：值从栈槽拷贝——getter 由
/// 调用方给出。返回关闭个数。
template <class Getter, class OnClose>
inline int do_close_upvals(std::vector<UpVal*>& open, int level, Getter&& get,
                           OnClose&& on_close) {
  int n = 0;
  while (!open.empty() && open.back()->p_slot >= level) {
    UpVal* uv = open.back();
    uv->value = get(uv->p_slot);
    uv->closed = true;
    open.pop_back();
    // luaF_closeupval 的 GC 半边（见 Collector::close_upval）：**闭态上值
    // 不能是灰的**，否则下一轮 markold 跳过它、它的值被当垃圾收掉。
    on_close(uv, uv->value);
    ++n;
  }
  return n;
}

inline constexpr int kMultRet = -1;     // LUA_MULTRET
/// 参考的 MAXSTACK = min(LUAI_MAXSTACK, MAXSTACK_BYSIZET) = **1000000**
/// （ldo.c:186-207）。以前写 1<<20（1048576），cstack.lua 的
/// `final count: 250044` 直接对不上——那是 1000000 / 每帧槽数。
inline constexpr int kMaxStack = 1000000;
/// STACKERRSPACE（ldo.c:182）= **200**：栈溢出时把栈扩到 MAXSTACK + 这个数，
/// **给错误处理（msgh/traceback）留空间**；在那片额外区里还要更多就是 errerr
/// （ldo.c:360-385）。
/// 这个数**直接进可观测面**：cstack.lua 的 `final count: 250044` 就是
/// (MAXSTACK + 200) / 每帧 4 槽。以前按"2*LUA_MINSTACK"推成 40，计数差 39。
inline constexpr int kErrStackSpace = 200;
/// `CallInfo::old_errfunc` 的"没设过"哨兵（槽号 -1 是合法的"没有"）
inline constexpr int kErrfuncUnset = -2;
/// msgh 嵌套的两档上限（对应参考 luaE_checkcstack 的 200/220 两档，只是
/// 按本侧更大的 C++ 帧缩了距离）：
///   * soft = 175：**仍跑一次 msgh**，但错误对象换成 "C stack overflow"
///     ——errors.lua:639 的 `xpcall(error, err, 300)` 期望的正是这句；
///   * hard = 190：直接 errerr（"error in error handling"），给"msgh 自己
///     永远报错"（errors.lua:591）收尾。190 是实测 197 层爆原生栈前的余量。
inline constexpr int kMsghSoftDepth = 175;
inline constexpr int kMsghHardDepth = 190;
inline constexpr int kMaxCCalls = 200;  // LUAI_MAXCCALLS（"C stack overflow"）
inline constexpr int kMinStack = 20;    // LUA_MINSTACK（钩子/调用点保证的最小余量）

/// CI 链在"跨调用持有的帧指针"还活着的时候被清掉了 —— 这是**结构性**错误，
/// 不是可以恢复的状态：CI 链是 `std::deque<CallInfo>`，`clear()` 连节点一起
/// `free`，那个指针当场悬空，再写一次就是释放后使用。
///
/// 为什么这里要 abort 而不是 assert：两个构建都是 `RelWithDebInfo -DNDEBUG`，
/// `assert` 被整个编掉（AGENTS §2），而"写进已 free 的 deque 节点"在 asan 之外
/// **完全静默**——它不会立刻崩，只会在很久以后以不相干的形状出现。走
/// "返回值 + 显式 abort"，范例是 `Collector::check_invariant`。
///
/// 参考为什么没有这一格：它的 CallInfo 是**链表**，`resetCI`（lstate.c）只把
/// `L->ci` 挪回 `base_ci`、`nci = 0`，**不释放节点**。本侧换成按值存的 deque
/// 之后，"重置不释放"这条隐含前提没人继承过来。
[[noreturn]] inline void ci_chain_lost(const char* site) {
  // 只用 fputs，不用 fprintf：模块接口里引 libc 的格式化函数会触发
  // `-WTU-local-entity-exposure`（AGENTS §6，`hex_ptr` 是同一个坑的先例）。
  std::fputs("CI chain lost at ", stderr);
  std::fputs(site, stderr);
  std::fputs(": 调用帧已被清空，而调用方还要往回写。\n"
             "  唯一会清空**当前线程** CI 链的动作是 coroutine.close() 关自己，\n"
             "  它抛 DeoptReason::CoClose —— 那条 Raise 不该在 pcall/xpcall 的\n"
             "  catch 里挂续延（协程已结束、n_cont 刚被归零），必须原样穿到\n"
             "  resume_into 的 CoClose 分支。\n",
             stderr);
  std::abort();
}

/// 调用信息（lstate.h CallInfo 的数据化）：全部是索引/值，可搬移。
/// 调用帧。**字段顺序是刻意的**：前九个是 `execute` 每条指令都要读的，塞进
/// 第一个缓存行（42 字节）；其余只在调用/返回/报错/钩子这些冷路径上读。
/// 挪字段不改变任何语义，但把"每条指令摸两次缓存行"变成一次。
struct CallInfo {
  // ---------------------------------------------------------------- 热区
  /// 取指用：= `p->src->code.data()`。为什么存派生值而不是现算：
  /// `ci.p->src->code[k]` 是 p → src → vector.data **三次依赖加载**，而它在
  /// 每一条指令的路上；参考的 `savedpc` 直接指在 code 数组里，一次加载。
  /// **只有两处写**（precall 推帧、OP_TAILCALL 复用帧），C 帧恒 nullptr。
  const proto::Instruction* code = nullptr;
  /// 常量表：= `p->k.data()`。同上，两处写。
  const Value* k = nullptr;
  const RProto* p = nullptr;  // nullptr = C 帧
  std::uint32_t pc = 0;      // 下一条指令（参考 savedpc 同款语义）
  int base = 0;              // 寄存器 0 = func + 1
  /// 本帧卡在"关闭 tbc"中（参考 CIST_CLSRET），>= 0 = 待关清单的下界。
  /// 关键：tbclist **本身就是待关清单**（close_tbc 逐条弹出），`__close` 里
  /// yield 展开时销毁的只是 close_tbc 的 C++ 循环状态，清单还在——所以"续关"
  /// 天然可重入，重入本帧时先续关、再补做被推迟的动作（M5c-2 Stage 3）。
  int close_level = -1;
  /// yield 打断的是**哪条指令**（参考 `ci->u.l.savedpc - 1`）。resume 后
  /// `execute` 先用 `finish_op` 把它补完（参考 `luaV_finishOp`）——否则
  /// 元方法交回的值没人搬到结果寄存器，条件跳也漏掉。`-1` = 没有被打断。
  int yield_pc = -1;
  bool is_c = false;
  /// 参考 `CallInfo.u.l.trap`：**本帧要在每条指令前停一下**（行/计数钩子）。
  /// 它是"本帧要不要进 trace_exec"的唯一判据，所以 `sethook` 必须沿 CI 链把它
  /// 置起来（参考 ldebug.c:116 的 `settraps`），否则已经跑起来的帧永远看不见
  /// 新装的钩子。
  bool trap = false;

  // ---------------------------------------------------------------- 冷区
  int func = 0;              // 函数值所在槽（VARARGPREP 后可右移）
  int top = 0;               // 帧顶 = func + 1 + maxstacksize
  int nresults = 0;          // 调用方要的结果数；kMultRet = 全收
  CFn cf = nullptr;           // C 帧的函数
  int nextraargs = 0;        // VAHID 隐藏实参数（u.l.nextraargs）
  /// 本帧是**穿过几个 `__call` 元方法**调起来的（参考 callstatus 里的
  /// CIST_CCMT 字段，上限 15）。每穿一个就把被调对象塞进参数位，所以报错时
  /// 这些实参要叫 "bad extra argument #N" 而不是 "bad argument #N"
  /// （实测 `setmetatable({}, {__call = string.rep})("x","3x")`；官方
  /// errors.lua 的 "__call 链" 一节专测它）。
  int nccmt = 0;
  bool fresh = false;        // CIST_FRESH：宿主边界
  /// CIST_TAIL：**本帧是被尾调用复用起来的**（OP_TAILCALL 的 Lua 分支就地
  /// 改写了这个 CallInfo，不推新帧）。两个可观察后果：① `debug.getinfo` 的
  /// `istailcall`；② `getfuncname` 对尾调用帧**找不到名字**（参考 ldebug.c:325
  /// 的 `!(ci->callstatus & CIST_TAIL)`——名字要从调用者的字节码推，而尾调用
  /// 已经把那个字节码跨过去了）。`debug.traceback` 还会在此时追加
  /// "\n\t(...tail calls...)"。
  bool tail = false;
  /// CIST_HOOKED：**本帧正在跑钩子**。两个可观察后果：① `getinfo(…,"r")` 只在
  /// 这个标志下才给 ftransfer/ntransfer（ldebug.c:377）；② 报错时函数名解析
  /// 对它给 `("?")`/`"hook"`（ldebug.c:661）。
  bool hooked = false;
  /// 被 yield 打断的保护帧：进保护点前的 `L->errfunc`（用于重入时还原，
  /// 参考 finishpcallk 的 `L->errfunc = ci->u.c.old_errfunc`）。
  int old_errfunc = kErrfuncUnset;
  /// CIST_FIN：本帧正在**调用一个终结器**（参考 lgc.c:983 在 GCTM 前
  /// `L->ci->callstatus |= CIST_FIN`）。可观测面只有一处：`__gc` 里
  /// `debug.getinfo(1)` 的 namewhat/name 是 `metamethod`/`__gc`
  /// （ldebug.c:665；db.lua:919-923 的终结器断言）。
  bool fin = false;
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

/// CI 链。**为什么不裸用 `std::deque`**：`execute` 的循环头每条 VM 指令都要
/// "深度"和"栈顶帧"这两个数，而 libstdc++ 的 `deque::size()` 要跨节点算数——
/// 实测编出来是 **20 条机器指令、含两次 64 位乘法**（除以节点步长的那个魔数
/// `0x8e38e38e38e38e39`，objdump 在 execute+0x5a 处能看见），`back()` 还要再判
/// 一次"当前块走到边界没有"。取指路径因此比指令本身贵。这里把两个数缓存成成员。
///
/// **缓存不会悄悄过期——这是选包装类而不是加注释的理由**：变更只能走
/// push_back/emplace_back/pop_back/clear，底层 deque 是私有的，直接碰的写法
/// 编不过（AGENTS §5：判据要机制化，不能靠人记得）。
///
/// 不许拷贝也不许移动：`top_` 指向 `d_` 里的元素，复制一份就会指向别人的节点。
/// （编译不过 = 证明过去没人这么用；真需要移动时再写 fixup，别静默留坑。）
class CallStack {
  /// 每块 32 帧。**为什么不是 std::deque**：libstdc++ 的 deque 节点按
  /// `512 / sizeof(CallInfo)` 算，CallInfo 是 136B ⇒ **3 帧一个节点**，
  /// 于是每 3 次 push/pop 就有一次 `operator new/delete`（408B）。`call`
  /// 基准 20M 次调用实测 `pop_back` 占 31%、`_M_push_back_aux` 占 5.7%。
  /// 这里用固定块：32 帧一次分配，push/pop 只移动下标；块地址永不移动，
  /// 所以 `CallInfo&` 的稳定性与 deque 相同（`precall`/`poscall`/宿主库
  /// 都靠这个）。
  static constexpr std::size_t kBlock = 32;
  struct Block {
    alignas(CallInfo) unsigned char data[kBlock * sizeof(CallInfo)];
    CallInfo* slot(std::size_t i) {
      return std::launder(
          reinterpret_cast<CallInfo*>(data + i * sizeof(CallInfo)));
    }
    const CallInfo* slot(std::size_t i) const {
      return std::launder(
          reinterpret_cast<const CallInfo*>(data + i * sizeof(CallInfo)));
    }
  };

 public:
  CallStack() = default;
  CallStack(const CallStack&) = delete;
  CallStack& operator=(const CallStack&) = delete;
  CallStack(CallStack&&) = delete;
  CallStack& operator=(CallStack&&) = delete;

  std::size_t size() const { return n_; }
  bool empty() const { return n_ == 0; }
  CallInfo& back() { return *top_; }
  const CallInfo& back() const { return *top_; }
  CallInfo& operator[](std::size_t i) { return *at(i); }
  const CallInfo& operator[](std::size_t i) const { return *at(i); }
  /// 就地构造并交回新帧（`std::deque::emplace_back` 返回 void，C++23 也是，
  /// 所以推帧要拿引用的地方只能走这里）。
  CallInfo& emplace_back() {
    CallInfo* p = at(n_);
    std::construct_at(p);
    top_ = p;
    ++n_;
    return *p;
  }
  void push_back(const CallInfo& ci) {
    CallInfo* p = at(n_);
    std::construct_at(p, ci);
    top_ = p;
    ++n_;
  }
  void pop_back() {
    --n_;
    std::destroy_at(at(n_));
    top_ = n_ == 0 ? nullptr : at(n_ - 1);
    if (n_ % kBlock == 0) release_empty_tail();
  }
  void clear() {
    for (std::size_t i = 0; i < n_; ++i) std::destroy_at(at(i));
    blocks_.clear();
    spare_.reset();
    top_ = nullptr;
    n_ = 0;
  }

  // ---- 只读遍历（钩子置 trap、GC 标帧、缩栈算用量都走这里）----
  // 迭代器**改不了容器结构**（包装类没暴露 insert/erase），所以它动不到缓存。
  class iterator {
   public:
    iterator(CallStack* s, std::size_t i) : s_(s), i_(i) {}
    CallInfo& operator*() const { return *s_->at(i_); }
    CallInfo* operator->() const { return s_->at(i_); }
    iterator& operator++() { ++i_; return *this; }
    bool operator!=(const iterator& o) const { return i_ != o.i_; }
   private:
    CallStack* s_;
    std::size_t i_;
  };
  class const_iterator {
   public:
    const_iterator(const CallStack* s, std::size_t i) : s_(s), i_(i) {}
    const CallInfo& operator*() const { return *s_->at(i_); }
    const CallInfo* operator->() const { return s_->at(i_); }
    const_iterator& operator++() { ++i_; return *this; }
    bool operator!=(const const_iterator& o) const { return i_ != o.i_; }
   private:
    const CallStack* s_;
    std::size_t i_;
  };
  iterator begin() { return iterator(this, 0); }
  iterator end() { return iterator(this, n_); }
  const_iterator begin() const { return const_iterator(this, 0); }
  const_iterator end() const { return const_iterator(this, n_); }
  /// 整链替换（"错死的协程 close 时把快照装回去"那一格）。**唯一一处**允许
  /// 从别处灌一整串帧进来，所以缓存由它自己重算，别的地方一律走 push/pop。
  template <class It>
  void assign(It first, It last) {
    clear();
    for (; first != last; ++first) push_back(*first);
  }

 private:
  CallInfo* at(std::size_t i) {
    const std::size_t b = i / kBlock;
    if (b >= blocks_.size()) grow(b + 1);
    return blocks_[b]->slot(i % kBlock);
  }
  const CallInfo* at(std::size_t i) const {
    return blocks_[i / kBlock]->slot(i % kBlock);
  }
  void grow(std::size_t nblocks) {
    while (blocks_.size() < nblocks) {
      std::unique_ptr<Block> b = std::move(spare_);
      if (!b) b = std::make_unique_for_overwrite<Block>();
      blocks_.push_back(std::move(b));
    }
  }
  void release_empty_tail() {
    if (blocks_.size() <= 1) return;  // 留一块给下次（call/return 循环复用）
    if (!spare_) spare_ = std::move(blocks_.back());
    blocks_.pop_back();
  }

  std::vector<std::unique_ptr<Block>> blocks_;
  std::unique_ptr<Block> spare_;
  CallInfo* top_ = nullptr;
  std::size_t n_ = 0;
};

/// 一个执行上下文（参考 lua_State 的"线程"部分——**不是 OS 线程**，
/// 单 OS 线程 cooperative 协程）。每个协程持一份；VM 用 cur 指向当前
/// 活跃者，resume/yield 只切 cur 指针（main 的数据在协程运行期不动）。
/// 共享态（GC/globals/元表/对象存储）在 VM，不在此。
struct Thread {
  /// 初始栈槽数。**为什么不是参考的 256**：本方言的 `Value` 是 32 字节
  /// （ADR-0008 的 16B 内联载荷），256 槽就是 **8KB 现alloc现清零**，而参考
  /// 256 槽只要 4KB。实测每个 `coroutine.create` 的开销随这个数线性走
  /// （256→139ms、128→96ms、64→69ms、32→58ms，6 万次创建），而协程跑起来
  /// 之后 `ensure` 会按需翻倍扩，32 与 256 在"创建+跑一轮"的格子上测不出差别。
  /// **栈的字节数不是可观测面**（AGENTS §7 已登记 `collectgarbage("count")`
  /// 绝对值不可对拍；栈深度阈值锚在 kMaxStack，与初值无关），所以这里可以选。
  /// 主线程也走这个初值：多出来的那几次 resize 是一次性的，startup 格实测不动。
  std::vector<Value> stack{std::size_t(32)};
  CallStack cis;                             // 调用链（数据，非原生栈帧）
  int top = 0;                                 // 栈顶（索引）
  std::optional<PendingErr> pending;           // 展开中待处理的错误
  std::vector<UpVal*> openupvals;              // 开态上值，按槽升序
  std::vector<int> tbclist;                    // <close> 槽索引，升序
  /// 错误展开时被弹掉的帧（**弹栈顺序**：最近的在前面）。参考的错误展开
  /// 只 longjmp、**根本不弹 CI 链**，所以一个"错死"的协程上
  /// `debug.traceback(co)` 还能看到整条调用栈；本侧的状态机逐帧 pop_back，
  /// 于是要在弹掉之前留一份快照，协程死时倒回去装进 `cis`（db.lua:843-848）。
  /// 只留两头（内层 32 + 外层 32 + 总数）：`luaL_traceback` 折叠时中间那段
  /// 只打印 "(skipping N levels)"，从不读帧本身。
  std::vector<CallInfo> unwind_head;   // 先弹掉的（最内层）
  /// 错死协程的帧快照。**为什么是 vector 而不是 deque**：`std::deque` 一构造就
  /// 抢一个节点 + 一张 map（本仓 CallInfo 是 136 字节 ⇒ 节点 408B），而这块
  /// 只有"协程错死"才用得到。实测每个 `coroutine.create` 因此多两次分配。
  /// 上限 kUnwindKeep=32，`pop_front` 用 erase(begin()) 的 O(32) 挪动换掉
  /// 常驻分配——**错误路径慢一点没关系，创建路径是热的**。
  std::vector<CallInfo> unwind_tail;   // 最后弹掉的（最外层）
  int unwind_count = 0;                // 真实被弹掉的帧数
  /// 当前的错误处理函数（参考 `L->errfunc`：**栈槽号**，-1 = 没有）。
  /// 参考在 luaD_pcall 里把 msgh 的栈索引存进 L->errfunc，luaG_errormsg 在
  /// **抛出的那一刻**用它调 msgh——所以 msgh 看到的栈还没展开（`locals.lua`
  /// 的 "in metamethod 'close'"、`errors.lua` 的深递归 traceback 都靠这个）。
  int errfunc = -1;
  /// msgh 的**嵌套深度**（msgh 自己报错会再跑 msgh）。只用来在原生栈耗尽
  /// 之前转成 errerr：参考靠"201..219 放行"撑到 220，但本侧每个 msgh 层级
  /// 的 C++ 帧更大（~40KB），实测 197 层就爆原生栈。这个计数**只影响**错误
  /// 处理路径，不碰普通 C 调用的 200 档边界（errors.lua 的 "C stack
  /// overflow" 仍然在 200）。
  int msgh_depth = 0;
  /// 本线程上"挂着续延的保护帧"条数（CallInfo::cont 非空者）。错误展开时
  /// 据此决定要不要扫 CI 链找收口点：为 0 直接跳过，否则深递归的逐帧弹栈
  /// 会退化成 O(n²)（V15 实测 208 秒）。
  int n_cont = 0;
  /// **不可 yield 帧**的层数（参考 nCcalls 高 16 位那套，lstate.h:104 的
  /// `yieldable(co)`）。只有 `luaD_callnoyield` 会加它，而目前本侧唯一的
  /// 使用者是 `__gc`（GCTM 走的就是 callnoyield）。
  /// 实测的两条可观测后果：`__gc` 里 yield 报 **"attempt to yield across a
  /// C-call boundary"**（不是"outside a coroutine"——那条是 main 专属），
  /// 且 `coroutine.isyieldable()` 在协程里的 `__gc` 内返回 **false**。
  int n_noyield = 0;
  // ---- 调试钩子（lstate.h:287-311 的 hookmask/basehookcount/hookcount/
  //      allowhook/oldpc/transferinfo）----
  // 参考还有一个 `lua_Hook hook`（宿主 C 函数指针），本侧的钩子处理器是 Lua
  // 函数，存在 registry 的 `_HOOKKEY[本线程]` 里（就是参考 `hookf` 查的那张表），
  // 所以这里**不需要**函数字段：`hookmask != 0` 与参考的 `hook != NULL` 等价
  // （lua_sethook 把两者一起清零）。
  /// 位掩码：c=1、r=2、l=4、count=8（lua.h 的 LUA_MASK*）。
  int hookmask = 0;
  int basehookcount = 0;  ///< debug.sethook 的第 3 参（debug.gethook 的第 3 返回值）
  int hookcount = 0;      ///< 剩余计数（resethookcount 把它重置成上面那个）
  bool allowhook = true;  ///< 钩子里不许再进钩子（参考同名标志）
  /// 上一次行钩子时的"下一条指令下标"，用来判"行变了没有"（ldebug.c:963）。
  /// 可以是 **-1**（rethook 从 `pcRel(savedpc)` 算出来的，savedpc 指着 code[0]
  /// 时就是 -1），所以它是有符号量而不是下标。
  int oldpc = 0;
  /// 本次钩子事件转移的值范围（`getinfo(…,"r")` 的 ftransfer/ntransfer）。
  /// 参考放在 global_State 旁边的 per-thread 结构里，且**只有 hooked 帧**读得到。
  int ftransfer = 0;
  int ntransfer = 0;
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

/// 一个协程 = 一份 Thread + 状态 + 待跑的 body。M5b-2a 纳入 GC
/// （LUA_VTHREAD，参考的 lua_State 本来就在 allgc 里）：协程不再被 VM 持有，
/// 只被"引用它的地方"持有——和参考一致，挂起中的协程靠 resumer 栈上的
/// 参数槽保命，没人引用就是垃圾。tt 由分配器写 VTHREAD（**不含 collectable
/// 位**，头字段一律是裸 tag；值里的 ctb 由 set_thread 负责）。
struct Coroutine : GCObject {
  GCObject* gclist = nullptr;  ///< 灰名单链接（lstate.h lua_State.gclist）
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

/// 分配一个"外部可回收对象"：内存走 Collector（记账 + OOM 注入 + 紧急 fullgc
/// 重试），构造后**立刻** link_object 入 allgc——两步之间不许有失败点。
/// 为什么不能像参考的 luaC_newobj 那样一步到位：见 Collector::alloc_object
/// 的注释（placement new 会覆盖刚写好的头字段）。
template <class T, class... A>
inline T* gc_new(gc::Collector& gc, std::uint8_t tag, A&&... a) {
  void* p = gc.alloc_object(sizeof(T));
  T* x = ::new (p) T(std::forward<A>(a)...);
  gc.link_object(static_cast<GCObject*>(x), tag);
  return x;
}

/// Proto 的 source 字段（参考的 `ar->source`）：**没有源码时是 "=?"**
/// （funcinfo：`p->source == NULL` 用 "=?"，dump 剥掉调试信息就是这个形状）。
inline std::string_view proto_source(const proto::Proto& p) {
  return p.source ? std::string_view(*p.source) : std::string_view("=?");
}
/// short_src = luaO_chunkid(source)（funcinfo 末尾那句）。pos_prefix 与
/// debug.getinfo 共用这一条——**曾经有第二份"简化版"住在 VM 里**，它把字符串
/// 源码渲染成 5.1 的 (string)xxx 且完全不截断，两份还互不知情。
inline std::string proto_short_src(const proto::Proto& p) {
  return chunk_id(proto_source(p));
}

/// 一个 VM = global_State + 主线程（M5e 协程线程共享 GlobalState 部分）。
///
/// **不再有线程局 "current_vm"**：Collector 自带 `ctx()`，所有回调
/// （error/roots/终结器/紧急抬根）都从它拿 VM。于是同一 OS 线程可以同时存在
/// 多台 `embed::State`；同一台 VM 仍然不可跨线程并发访问（与参考 Lua 同规）。
struct VM {
  explicit VM(gc::Collector& g) : gc_(g) {
    gc_.set_ctx(this);
    // 主线程也是 allgc 上的普通对象（参考的 mainthread 同样在链上，每轮被
    // 清扫翻白）。它**不能**是 VM 的值成员：成员没有"翻白"那一步，
    // mark_object 见它恒黑就直接跳过，整条主栈永远不会被标记。
    main_co = new_coroutine();
    cur = main_co;
  }
  /// lua_close 的对应物：**先跑完待跑的终结器**（参考 close_state →
  /// luaC_freeallobjects → callallpendingfinalizers），再清掉 Collector 的
  /// `ctx`。顺序不能反：终结器回调 `fin::call_gc` 靠 `Collector::ctx()` 找回
  /// VM，而宿主侧的声明顺序是 Collector 在前、VM 在后（VM 持 Collector
  /// 引用）⇒ VM 先析构，等 `~Collector` 的 free_all 再跑就只剩已析构的 VM
  /// （以前的"关闭期 __gc 不跑"就是这么来的；gc.lua 末尾一句
  /// `>>> closing state <<<` 专测它）。
  ~VM() {
    gc_.close_state();
    gc_.set_ctx(nullptr);
  }

  gc::Collector& gc_;
  // ---- 执行上下文（当前活跃协程 + main；main 也是协程对象，
  //      coroutine.running/status 才需要它是个 thread 值） ----
  Coroutine* main_co = nullptr;
  Coroutine* cur = nullptr;
  // ---- 全局状态（global_State，所有线程共享） ----
  obj::Table* globals = nullptr;  // _ENV 表
  /// 参考的 l_registry（**普通表，字符串键**）。`debug.getregistry()` 直接把它
  /// 交给 Lua，所以里面的键是可观察面：实测参考有 `_LOADED`/`_PRELOAD`/
  /// `_CLIBS`（+ io/os 的 `_IO_input`/`FILE*`/`luaL_ref` 整数键，波 6 才补）。
  /// 关键一条：`debug.getregistry()._LOADED == package.loaded` **为真**——
  /// 它们是同一个表对象，所以 loaded/preload 必须从这里取，另建一张就错了。
  obj::Table* registry = nullptr;
  /// 参考放在 l_registry 的 LOADED 键（`package.loaded` 就是它）。
  /// **两个消费者**：① `pushglobalfuncname`
  /// 的搜索面（报错时给函数找点号名，见 vm::argerr）；② M6 package 那批的
  /// `package.loaded`。形状照参考：键是库名，值是库表，`"_G"` → 全局表本身。
  obj::Table* loaded = nullptr;
  /// `package` 表与 `package.preload`（参考放在 registry 的 _PRELOAD 键）。
  /// **两个都要在 roots 里 mark**：它们从 globals 也可达，但 `package = nil`
  /// 之后 searchers 还得能用（参考靠"package 是 searcher 的上值"活着，本侧
  /// CFn 没有上值，只能自己当根）。
  obj::Table* package = nullptr;
  obj::Table* preload = nullptr;
  /// luaL_loadfilex(L, path, mode) 的对应物（**由宿主注入**，理由与 Collector::Ext
  /// 同：解析与代码生成在 lua.parse/lua.code，而 lua.load 之下没有它们；库层要的是
  /// "给我 一个能跑的 chunk"，不该为此把整条编译链拖进 lua.libs）。
  /// mode 用 `const char*`：**nullptr 才是"缺席"**（参考的 NULL ⇒ "bt"），空串是
  /// 用户显式给的 mode，两者行为不同（实测 `load(s, nil, "")` 要报错）。
  /// 成功：把闭包压上栈顶并返回它的槽；失败：返回 -1 并把消息写进 err。
  int (*load_file_fn)(VM& vm, const std::string& path, std::string& err,
                      const char* mode) = nullptr;
  /// luaL_loadfilex(L, NULL, mode)：读 **stdin**、chunkname 是 "=stdin"。
  /// `loadfile()` / `dofile()` 不传文件名时走这条（参考行为，实测）。
  int (*load_stdin_fn)(VM& vm, std::string& err, const char* mode) = nullptr;
  /// luaL_loadbufferx(L, s, len, name, mode)：`load(串或数字, 名字, mode)`。
  /// 与文件那条的差别是**不跳 BOM/shebang**（参考只在 luaL_loadfilex 里 skipcomment）。
  int (*load_text_fn)(VM& vm, std::string src, const std::string& chunkname,
                      const char* mode, std::string& err) = nullptr;
  /// lua_dump 的对应物（**同样由宿主注入**：dumper 在 lua.dump，理由与上面几条同）。
  /// `f` 必须是 Lua 闭包（调用方负责先判，参考的判据是 "Lua function expected"）。
  /// 返回字节串；strip = 参考 lua_dump 的最后一个参数（剥掉行号/局部变量/上值名）。
  std::string (*dump_fn)(VM& vm, const Value& f, bool strip) = nullptr;
  obj::Table* mt[16] = {};        // G->mt[ttype]（ltm 装配）
  obj::TString* tmname[32] = {};  // G->tmname（luaT_init 驻留，前 25 项）
  // ---- 对象存储 ----
  // M5a 的四个 deque（upval/closure/coroutine/rproto）是"只泄漏不悬垂"的
  // 临时桩，M5b-2a 退役：它们按构造就回收不了（deque 的块不是逐对象分配，
  // 收集器既扫不到也放不掉）。现在这些对象一律由 Collector 分配、挂在
  // allgc 上，见 gc_new 与下面的工厂。
  std::vector<std::unique_ptr<Proto>> protos;  // loader 产物所有权（非 GC 对象）
  // ---- math.random 的发生器状态（M6 第六批）----
  // 参考把它放在一个 UData 里（lmathlib.c 的 RanState，作为 random/randomseed
  // 两个 C 闭包的上值）；本侧 UData 还没做，直接放 VM。**表示不同但不可观察**
  // （那个 UData 从 Lua 侧看不见，math.random 不是它）。
  // **引擎与参考不同形**是明确决策，后果（官方 math.lua 853-877 行永远过不去）
  // 见 AGENTS §7。初值掺一个 ASLR 派生的量，让"不播种直接 random()"两侧都
  // 不可预测（参考掺的是时间与地址，luaL_makeseed）。
  std::uint64_t rng_s0 =
      reinterpret_cast<std::uintptr_t>(this) + 0x9E3779B97F4A7C15ull;
  std::uint64_t rng_s1 =
      reinterpret_cast<std::uintptr_t>(this) ^ 0xBF58476D1CE4E5B9ull;
  int c_calls = 0;                 // LUAI_MAXCCALLS 计数
  // ---- 装配钩子（模块环断点） ----
  int (*call_fn)(VM& vm, int func, int narg, int nresults) = nullptr;  // lua.vm
  /// 外部字段访问的**内联缓存快路径**（由 lua.ffi 在第一次建元表时安装）。
  ///
  /// 方向为什么是 state/vm ← ffi：字段读取要懂 `Borrowed` 的 epoch、`Owned`
  /// 控制块和错误文案，那些都在 lua.ffi；而 lua.vm 不能 import lua.ffi
  /// （ffi 依赖 state）。函数指针是既有的反向注入手法（call_fn/tryfunc_fn
  /// 同款）。没有注册任何外部类型时它是 nullptr，热路径只多一次判空。
  ///
  /// 返回 true = 已经处理完（结果/写入都已落地）；false = 交回通用路径。
  /// **失败一律返回 false，不在快路径里抛错**：错误文案与 `skip=` 的位置
  /// 语义由 `__index`/`__newindex` 的 C 帧负责，快路径不复制那套规则。
  bool (*extern_get_fn)(VM& vm, const RProto* p, std::uint32_t site,
                        const Value& obj, const Value& key, Value& out) = nullptr;
  bool (*extern_set_fn)(VM& vm, const RProto* p, std::uint32_t site,
                        const Value& obj, const Value& key,
                        const Value& val) = nullptr;
  void (*tryfunc_fn)(VM& vm, int func) = nullptr;                      // lua.ltm
  int (*closeprotected_fn)(VM& vm, int boundary,
                           int err_slot) = nullptr;  // lua.ltm：pcall 边界关 tbc
  /// lua_warning 的对应物（参考：`G(L)->warnf`，**默认 NULL 就是静默丢弃**）。
  /// 库本身不打印，打印是宿主的事（lauxlib.c 的 warnfon 加 "Lua warning: " 前缀，
  /// lua.c 启动时还发一条 "@off" 把警告关掉）。所以差分两侧默认都不出声——
  /// `__gc` 报错在参考里也是静默的，别自己加戏。
  /// `tocont` 是参考那个"分段合成"协议：warn("a","b","c") 发三次 lua_warning，
  /// 前两次 tocont=1（不换行、不写前缀），最后一次 tocont=0 收尾。
  /// **状态机在宿主侧**（warnfon → warnfcont → warnfon），库只负责按序发。
  void (*warn_fn)(VM& vm, const std::string& msg, bool tocont) = nullptr;

  // ---------- 当前线程访问器（per-协程状态经 cur） ----------
  std::vector<Value>& stack() { return cur->thread.stack; }
  CallStack& cis() { return cur->thread.cis; }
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

  // ---------- 错死协程的错误栈快照（见 Thread::unwind_*） ----------
  static constexpr int kUnwindKeep = 32;
  /// 弹掉一帧之前先记一份（错误展开的状态机调用）。
  void record_unwind_frame(const CallInfo& c) {
    Thread& t = cur->thread;
    ++t.unwind_count;
    if (static_cast<int>(t.unwind_head.size()) < kUnwindKeep) {
      t.unwind_head.push_back(c);
    } else {
      t.unwind_tail.push_back(c);
      if (static_cast<int>(t.unwind_tail.size()) > kUnwindKeep)
        t.unwind_tail.erase(t.unwind_tail.begin());  // pop_front（≤32 项）
    }
  }
  /// 错误被保护点吃掉了（pcall/xpcall/续延）：快照作废。
  void clear_unwind() {
    Thread& t = cur->thread;
    t.unwind_head.clear();
    t.unwind_tail.clear();
    t.unwind_count = 0;
  }
  /// 协程错死：把快照装回 `cis`（外层→内层，中间用占位帧）。之后所有
  /// 现成的 traceback/getinfo 代码都能照常工作——参考本来就不弹帧。
  void install_dead_frames() {
    Thread& t = cur->thread;
    const int total = t.unwind_count;
    if (total <= 0) return;
    std::vector<CallInfo> frames;
    frames.reserve(static_cast<std::size_t>(total));
    for (auto it = t.unwind_tail.rbegin(); it != t.unwind_tail.rend(); ++it)
      frames.push_back(*it);
    const int kept =
        static_cast<int>(frames.size() + t.unwind_head.size());
    for (int i = 0; i < total - kept; i++) frames.push_back(CallInfo{});
    for (auto it = t.unwind_head.rbegin(); it != t.unwind_head.rend(); ++it)
      frames.push_back(*it);
    t.cis.assign(frames.begin(), frames.end());
    clear_unwind();
  }

  // ---------- 栈原语 ----------
  Value& s(int i) { return cur->thread.stack[static_cast<std::size_t>(i)]; }
  const Value& s(int i) const { return cur->thread.stack[static_cast<std::size_t>(i)]; }
  /// luaD_growstack：只增不减；越限报 "stack overflow"（参考 MAXSTACK）。
  /// 越限时的**额外区**是规格的一部分（ldo.c:377-385）：先把栈扩到
  /// ERRORSTACKSIZE（MAXSTACK + STACKERRSPACE=200），再报错——msgh/traceback
  /// 需要那片空间才跑得起来（errors.lua 的 "stack overflow" 段）。已经在那片
  /// 额外区里还要更多 ⇒ `errerr`（"error in error handling"）。
  void ensure(int n) {
    const int size = static_cast<int>(cur->thread.stack.size());
    // **已经在错误额外区**（size = ERRORSTACKSIZE + 1；多出来的那一格是
    // `errerr` 的预留槽，见 errerr 的注释）。额外区里还能用
    // [kMaxStack, ERRORSTACKSIZE)，再往上就是"错误处理时又出错"。
    //
    // 这一档必须**先于** `n <= size` 判断：多出来的那一格不让业务代码拿到，
    // 否则 errerr 的载荷会被下一次 push 盖掉。**这条是边界纪律，不是量出来的**：
    // 实测把 +1 去掉之后 asan 档 vm_tests 370/370 全绿——`std::vector` 的容量
    // 富余让那一格越界写追不到（与 `result-fail-second-slot-unensured` 同一条
    // 已登记的 uncatchable）。
    if (size > kMaxStack) {
      if (n > kMaxStack + kErrStackSpace) errerr();
      return;
    }
    if (n <= size) return;
    if (n > kMaxStack) {
      // 普通增长越界：先扩到 ERRORSTACKSIZE，**再 +1 给 errerr 留一格**
      // （`errerr` 不许 ensure：那一格保证永远在 size 之内、又永远被这里的
      // 上限挡住，业务代码写不进来）。
      cur->thread.stack.resize(
          static_cast<std::size_t>(kMaxStack + kErrStackSpace + 1));
      error("stack overflow");
    }
    int ns = size;
    while (ns < n) ns *= 2;
    // **夹到 MAXSTACK**（参考 luaD_growstack 的 `if (newsize > MAXSTACK)
    // newsize = MAXSTACK;`）。不夹的话栈会长到 2 的幂（1048576），
    // "stack overflow" 的实际触发点上移——cstack.lua 的
    // `final count: 250044` 实测变成 262140。
    if (ns > kMaxStack) ns = kMaxStack;
    cur->thread.stack.resize(static_cast<std::size_t>(ns));  // 索引免疫搬移（宪法 3）
  }
  /// luaD_shrinkstack（ldo.c:419）：错误处理完把"错误额外区"收回去。
  /// 不收的话栈尺寸一直停在 ERRORSTACKSIZE（> kMaxStack），一直白占着。
  ///
  /// **处理栈溢出期间不许收**（参考同一条判据 `inuse <= MAXSTACK`）：此刻
  /// 保护点的槽号与错误对象可能就停在额外区（> kMaxStack），把数组缩到
  /// kMaxStack 就是把它们当场剪掉。实测症状（2026-11-03）：`xpcall(深递归,
  /// handler)` 的 handler 里再 `pcall(深递归)`，内层 pcall 的边界在额外区；
  /// 收栈之后 `ensure(func+1)` 重新报 "stack overflow"，于是 ERRERR 从
  /// `try_call` 的 **catch 块里**再抛一次，谁都不接，最后冒充外层 xpcall 的
  /// 错误（`errors.lua` 全门 `assert(msg == 15)` 的现场）。
  void shrink_stack() {
    Thread& t = cur->thread;
    if (static_cast<int>(t.stack.size()) <= kMaxStack) return;
    int inuse = t.top;
    for (const CallInfo& ci : t.cis)
      if (ci.top > inuse) inuse = ci.top;
    inuse += 1;
    if (inuse < kMinStack) inuse = kMinStack;
    if (inuse > kMaxStack) return;  // 还在额外区里用着，别收
    const int max = (inuse > kMaxStack / 3) ? kMaxStack : inuse * 3;
    if (static_cast<int>(t.stack.size()) <= max) return;
    int want = (inuse > kMaxStack / 2) ? kMaxStack : inuse * 2;
    if (want < static_cast<int>(t.stack.size()))
      t.stack.resize(static_cast<std::size_t>(want));
  }
  /// luaD_errerr（ldo.c:215）：**不再跑 msgh**、直接以 LUA_ERRERR 抛出。
  ///
  /// **这条路径不许分配，也不许 ensure**（AGENTS §4.4 的同一条纪律：报错的路径
  /// 自己再分配，就可能触发回收/再失败）。
  ///
  /// **但"再 push 一次就是 errerr→ensure→errerr 无限递归"这句要说清条件**
  /// （2026-11-03 把它写成负对照时实测出来的）：修复前确实如此——`pcall` 里套
  /// `xpcall(深递归, function (m) pcall(深递归) end)` 直接 SIGSEGV（rc=139，
  /// asan 的栈就是 errerr/ensure/push 三帧循环）。**那是合取**：当时
  /// `shrink_stack` 在处理栈溢出期间也收栈，把保护点剪掉，top 被留在数组末尾，
  /// push 才真的越不过去。现在 `ensure` 把数组扩到"errerr 的触发阈值 +1"，
  /// 而 push 只在 `top == size` 时才会再撞 errerr；gdb 实测 errerr 触发时
  /// top=1000196 / size=1000201 ⇒ 单独把这里换成 `push` **压不出任何差别**
  /// （h5、V139a/b、errors.lua 全门全部照旧）。所以这条机制的"缺席必挂"由
  /// `shrink-stack-during-stack-error` 承担，本函数自己的两条负对照登记为
  /// `uncatchable`（理由与实测三条都在 negctl.py 那条里），**别当"测过了"**。
  ///
  /// **参考也是"写一个字再抛"**（ldo.c:215 的 `luaD_errerr`：`luaS_newliteral`
  /// + `setsvalue2s(L, L->top.p, msg); L->top.p++`），只是它的数组永远比逻辑
  /// 大小多 `EXTRA_STACK=5` 格，所以"不 grow 直接写 top"总是合法。本侧的数组
  /// 没有那 5 格，于是用两条等价路径：
  ///   * 还没进错误额外区且正常区没满：普通压栈（`ensure` 不会越界）；
  ///   * 正常区刚好用满 / 额外区已满：消息放进 `ensure` 特意留下的**预留槽**
  ///     （kMaxStack + kErrStackSpace）。那一格永远在 size 之内（resize 时
  ///     +1），又永远被 ensure 的上限挡住（业务代码写不进来）。
  /// 消息串本身在装配期预 intern 并挂成常驻根（`init_errerrmsg`）⇒ 零分配。
  [[noreturn]] void errerr() {
    const Value& msg = gc_.errerrmsg();
    if (static_cast<int>(cur->thread.stack.size()) <= kMaxStack) {
      // 正常区还有空间：top+1 <= kMaxStack 时 push 一定成功。
      if (cur->thread.top < kMaxStack) {
        push(msg);
        throw Raise{SlotIndex{cur->thread.top - 1}, DeoptReason::Error};
      }
      // 正常区刚好用满（top == kMaxStack）：**不能走 push**——那会触发
      // `ensure` 的 "stack overflow"，而不是 ERRERR。先扩到带预留槽的大小。
      cur->thread.stack.resize(
          static_cast<std::size_t>(kMaxStack + kErrStackSpace + 1));
    }
    constexpr int kSlot = kMaxStack + kErrStackSpace;
    s(kSlot) = msg;
    throw Raise{SlotIndex{kSlot}, DeoptReason::Error};
  }
  void push(const Value& v) {
    ensure(cur->thread.top + 1);
    s(cur->thread.top++) = v;
  }

  // ---------- 错误（lerr/ldebug 接线） ----------
  /// luaG_runerror：intern("source:line: msg") → 压栈 → raise_value
  /// （= luaG_errormsg：**先跑 msgh 再抛**）。行号 0-based（方言）。
  /// skip=1：位置取调用点（C 库函数的 luaL_error level 1）；见 pos_prefix。
  [[noreturn]] void error(std::string msg, int skip = 0) {
    const std::string pre = pos_prefix(skip);
    obj::TString* ts = gc_.new_string(pre.empty() ? msg : pre + msg);
    Value v;
    set_gc(&v, reinterpret_cast<GCObject*>(ts));
    // **先上栈再 raise_value**：msgh 里任何一次分配都不能把这条消息收掉
    // （raise_value 只拿到一个 Value 引用，根必须在栈上）。
    push(v);
    raise_value(s(cur->thread.top - 1));
  }
  /// `luaD_throw(L, LUA_ERRMEM)` 的那半：**不跑 msgh**。参考的 OOM 路径
  /// （luaM_error / 预 intern 的 memerrmsg）绕开 luaG_errormsg——报错自己
  /// 还要分配的话就是无限递归。
  [[noreturn]] void raise_plain(const Value& v) {
    push(v);
    throw Raise{SlotIndex{cur->thread.top - 1}, DeoptReason::Error};
  }
  /// 指令预算耗尽。**与 `raise_plain` 同族：不跑 msgh**。
  ///
  /// 这不是"照抄 OOM 的谨慎"，是有具体逃逸形状的：`errfunc` 是脚本给的
  /// （`xpcall(f, msgh)` 设的），而耗尽之后计数还在继续（清理也要计费），
  /// 跑 msgh 就等于在配额之外再送它一段可无限的指令——
  /// `xpcall(f, function () while true do end end)` 正是这个形状。
  /// **资源上限的实现里，报错路径本身不许执行脚本代码。**
  [[noreturn]] void raise_budget(std::string msg) {
    const std::string pre = pos_prefix(1);
    obj::TString* ts = gc_.new_string(pre.empty() ? msg : pre + msg);
    Value v;
    set_gc(&v, reinterpret_cast<GCObject*>(ts));
    push(v);
    throw Raise{SlotIndex{cur->thread.top - 1}, DeoptReason::Budget};
  }
  /// 把一个**已存在**的值以 Budget 原因抛出，**不跑 msgh**。
  /// 给"错误已经在手上了，但这一条不许被脚本接住"的边界用
  /// （`c_wrap_call` 是现例：它本来就要重抛，只是不能走 `raise_value`）。
  [[noreturn]] void raise_value_budget(const Value& v) {
    push(v);
    throw Raise{SlotIndex{cur->thread.top - 1}, DeoptReason::Budget};
  }
  /// 逐指令计数耗尽的那一下（`hook::trace_exec` 里调）。
  ///
  /// **两次机会，都计费**：第一次抛普通错误（于是 `<close>` 照常跑），并给
  /// 清理**再一份**与本题等额的预算——不是常量（AGENTS §4："锚在常量上的
  /// 判据一定会失效"，而库越长越大 ⇒ 固定的清理额度会越来越松或越来越紧）。
  /// 第二次（清理自己也烧完）放弃剩下的清理、硬展开。
  ///
  /// 为什么不能"展开期停止计数"：那会把 `__close` 变成免费指令，
  /// `local x <close> = setmetatable({}, {__close = function ()
  ///   while true do end end})` 就挂在"清理"里——**要防的挂死换了个地方发生**。
  [[noreturn]] void budget_trip() {
    if (!budget_tripped) {
      budget_tripped = true;
      budget = budget_start;  // 清理的那一份
      raise_budget("instruction budget exceeded");
    }
    // 清理也烧完：不再计费（硬展开途中不该再有新 trip），交宿主收尾。
    budget_armed = false;
    throw Raise{SlotIndex{cur->thread.top}, DeoptReason::BudgetAbort};
  }
  /// lua_error：把一个**已存在**的值作为错误抛出（参考 wrap 的 raise 路径）。
  /// 抛出前错误值必须在栈上（seterrorobj 模式）。
  [[noreturn]] void raise_value(const Value& v) {
    Value obj = v;
    // luaG_errormsg（ldebug.c:840）：**先跑 msgh，再判 nil**。
    // msgh 在**抛出的那一刻**跑，所以它看到的栈还是完整的（参考只在
    // luaG_errormsg 里调 `luaD_callnoyield(errfunc, 1)`）。
    // msgh 自己报错会重新进本函数（errfunc 仍然设着）→ 递归直到 C 栈上限
    // → `errerr`（errors.lua:591 的 `xpcall(error, error)` 与 cstack.lua）。
    const int ef = cur->thread.errfunc;
    if (ef >= 0) {
      // 见 kMsghSoftDepth/kMsghHardDepth：两档上限。
      if (cur->thread.msgh_depth >= kMsghHardDepth) errerr();
      if (cur->thread.msgh_depth >= kMsghSoftDepth) {
        // 软层：**这一次仍然跑 msgh**，但把错误对象换成 "C stack overflow"
        // （= 参考第一档 CCallGuard 产出的消息）。若 msgh 又报错，下一层
        // 再去判断 hard（errerr）。
        obj::TString* ts = gc_.new_string("C stack overflow");
        set_gc(&obj, reinterpret_cast<GCObject*>(ts));
      }
      struct Depth {
        Thread& t;
        explicit Depth(Thread& th) : t(th) { ++t.msgh_depth; }
        ~Depth() { --t.msgh_depth; }
      } depth{cur->thread};
      const Value msgh = s(ef);
      const int func = cur->thread.top;
      ensure(func + 2);
      s(func) = msgh;
      s(func + 1) = obj;
      cur->thread.top = func + 2;
      call(func, 1, 1);  // luaD_callnoyield：msgh 里 yield 报 "across a C-call boundary"
      obj = s(func);
      cur->thread.top = func;
    }
    // nil 换成固定串（实测 `error()`、`error(nil)`、msgh 返回 nil 都得到它）。
    if (is_nil(&obj)) obj = no_error_object();
    push(obj);
    throw Raise{SlotIndex{cur->thread.top - 1}, DeoptReason::Error};
  }
  /// 上面那句兜底串。单独一个入口是为了让 xpcall 的 msgh 返回 nil 时也能换
  /// （参考在 luaG_errormsg 里一处覆盖两种情形，本侧的 msgh 在 catch 侧）。
  Value no_error_object() {
    Value v;
    set_str(&v, "<no error object>");
    return v;
  }
  /// 无位置前缀、也不跑 msgh（OOM 等，参考 memerrmsg 形态）
  [[noreturn]] void error_plain(std::string msg) {
    obj::TString* ts = gc_.new_string(msg);
    Value v;
    set_gc(&v, reinterpret_cast<GCObject*>(ts));
    raise_plain(v);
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
    // 参考 luaG_addinfo：`src == NULL`（`string.dump(f, true)` 剥掉了调试信息）
    // 打的是字面量 `"?:?: "`，不是"干脆不加前缀"。errors.lua:309 的
    // `checkerr("^%?:%?:", f, {})` 钉的就是这一格。
    if (!target.p->src->source) return "?:?: ";
    const int line =
        proto::get_func_line(*target.p->src, static_cast<int>(target.pc) - 1);
    if (line < 0) return {};  // 方言哨兵：无行信息不加前缀
    return proto_short_src(*target.p->src) + ":" + std::to_string(line) + ": ";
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
      case tt::TEXTERN:
      case tt::TEXTERN_OWNED:
      case tt::TEXTERN_SHARED:
        return "extern";  // 无 VM 上下文时的兜底（有 VM 走成员版）
      default: return "no value";  // LUA_TUPVAL 等内部类型不外露
    }
  }
  // ---------- 外部类型注册表（ADR-0015 决策 6） ----------
  // 注册表**挂在 VM 实例上**，不是模块级 inline 变量：插件与宿主各有一份
  // `lua_core` 时，inline 变量会各存一份，插件注册的东西宿主看不见。
  /// 外部类型的一个字段。`offset` 由**成员指针**在编译期给出，不是手抄的；
  /// 手抄的只有 `name`——那正是将来 AST 生成器要接管并对账的那一份。
  struct FieldInfo {
    enum Kind : std::uint8_t { Integer = 0, Number, Float, Boolean, Extern };
    std::string name;
    std::uint32_t offset = 0;
    std::uint8_t kind = Integer;
    std::uint32_t type_id = 0;  ///< kind == Extern 时是字段类型的 id
  };

  struct ExternType {
    std::string name;   ///< 短名（脚本侧 `type()` 返回它，全局唯一）
    bool scalar = true; ///< 标量可按值做表键；聚合体禁止（决策 2）
    std::uint32_t size = 0;  ///< 聚合体的字节数（tostring 只打有效字节）
    /// `size > 16` 且按值注册的类型走进 UData（`VEXTERN_BOX`）。与 `scalar`
    /// 分开是因为「大小」决定 payload 形态，「能否做键」是另一条规则。
    bool boxed = false;
    /// VM 拥有的对象（`ffi::OwnedType<T>`）：句柄指 UData 控制块，`__gc`/
    /// `__close` 由 FFI 装进共享元表。与 boxed 分开：boxed 是不可变值。
    bool owned = false;
    /// C++/Lua 共主（`ffi::SharedType<T>`）：控制块里放 shared_ptr。
    bool shared = false;
    std::vector<FieldInfo> fields;
    /// 该类型的共享元表（只装 `__index` / `__newindex` 两个轻 C 函数）。
    /// **必须进 `mark_roots_vm`**：C++ 侧这个裸指针 GC 看不见，不标根就是
    /// "回收元表 → 字段访问静默失效或 UAF"。
    obj::Table* meta = nullptr;
    /// 每类型的方法表（名字 → 未绑定的 C 函数）。`w:inc()` 编译成
    /// `w.inc(w)`：`__index` 在字段查不到时返回这里的函数，冒号调用把 w 当
    /// 第一个实参传回 thunk。**同样必须进 `mark_roots_vm`**。
    obj::Table* methods = nullptr;
  };
  using ExternField = FieldInfo;
  std::vector<ExternType> extern_types;
  std::unordered_map<std::type_index, std::uint32_t> extern_type_ids;
  /// 外部类型表/字段表/元表的**变更代数**。内联缓存只比较这个数：
  /// 追加字段或类型会让旧缓存里的 offset/kind 失效；注册期才改，运行期
  /// 不该增长。`1` 是初值，缓存 entry 的 0 表示"从未填过"。
  std::uint32_t extern_revision = 1;

  /// 取某个指令位置的内联缓存槽；第一次访问某 Proto 时按 code 大小分配。
  /// `site` 是**指令下标**。返回 nullptr 表示这条 Proto 没有可缓存的位置
  /// （例如 code 为空），调用方仍然可以走快路径，只是不缓存。
  ExternFieldCache* extern_cache_slot(const RProto* p,
                                      std::uint32_t site) const noexcept {
    if (p == nullptr || p->src == nullptr) return nullptr;
    try {
      if (p->extern_cache.empty())
        p->extern_cache.resize(p->src->code.size());
    } catch (...) {
      return nullptr;  // 缓存是可选的：分配失败就退化成每次查表
    }
    if (site >= p->extern_cache.size()) return nullptr;
    return const_cast<ExternFieldCache*>(&p->extern_cache[site]);
  }

  /// 宿主侧 `embed::LuaValue` / `LuaTable` 的 GC 根槽。**由宿主 API 管理**：
  /// 句柄存活期间 Value 必须被标根，否则 `run` 返回的表下一轮 GC 就没了。
  /// 空槽是 VNIL；`host_root_free` 复用释放的槽，避免每次读表都长一格。
  std::vector<Value> host_roots;
  std::vector<int> host_root_free;

  /// 契约清单项：一个 extern 的**机器可读**描述（ADR-0015 §10「诊断三件同源」：
  /// 注册表 dump、离线调用点校验器、报错消息里的类型名，读同一张表）。
  ///
  /// **为什么类型记字符串而不是 type id**：id 是本次进程的分配序号，跨进程
  /// 没有意义，而清单要喂给仓库外的工具（校验器、文档生成器）。字符串走
  /// `extern_type_name` ⇒ 与**报错消息同一个来源**，两边不可能各说一套；
  /// 哪天名字退化成兜底的 `"extern"`，dump 与报错会一起变差，当场看得见
  /// （校验工具专门有一格钉"标签不许是 extern"）。
  struct ContractFn {
    std::string name;
    std::vector<std::string> params;   ///< 按位置的类型标签
    std::vector<std::string> returns;  ///< 0 个（void）或 1 个（成功类型）
    std::string error;                 ///< may_fail 时是错误码枚举的短名
    bool may_fail = false;             ///< 返回 `Result<T,E>`
    bool invalidates_borrows = false;  ///< 契约 B：会让已发出的借用失效
    /// **脚本不可见**的宿主上下文（extern 带着一个宿主对象进来，见需求文档
    /// §3）。清单里要能区分它，但 `arity`/`params` **不含**它——校验器比的是
    /// 脚本调用点，多算一个参数会让所有带上下文的 extern 误报。
    bool has_context = false;
  };
  /// 成员函数契约：`(owner, name)` 唯一。`params` **不含 self**——脚本侧
  /// `w:inc(x)` 的 self 由接收者提供；校验器按接收者类型去查这张表。
  struct ContractMethod {
    std::string owner;                 ///< 类型短名（`Widget`）
    std::string name;                  ///< 方法名（`inc`）
    std::vector<std::string> params;   ///< 显式实参（不含 self）
    std::vector<std::string> returns;  ///< 0 个或 1 个
    std::string error;
    bool may_fail = false;
    bool invalidates_borrows = false;
  };
  /// **注册顺序**（不是哈希序）⇒ dump 可 diff。
  std::vector<ContractFn> contract_fns;
  std::vector<ContractMethod> contract_methods;

  void record_contract_method(ContractMethod m) {
    for (auto& e : contract_methods)
      if (e.owner == m.owner && e.name == m.name) { e = std::move(m); return; }
    contract_methods.push_back(std::move(m));
  }

  // ---- 每帧指令预算（ADR-0008 档位节第三件硬隔离，M7 追加项 ③）----
  //
  // **为什么不挂在 debug 计数钩子上**：钩子是 Lua 可见的——`debug.sethook(f,"c",N)`
  // 会把 `hookcount` 重置，一份能碰 debug 库的脚本就能把自己的配额清掉。预算与
  // 钩子**共用同一个逐指令入口**（`hook::trace_exec`，那是本 VM 唯一的每指令
  // 停点），但字段完全独立，`set_hooks` 碰不到它。
  //
  // **为什么是 per-VM 而不是 per-thread**：per-thread 的话，脚本可以用
  // `coroutine.resume` 链把预算乘 N 倍。配额是"这一帧这个脚本最多烧多少指令"，
  // 与它把活拆到几个协程里无关。
  //
  // **零成本是怎么保住的**：没开预算时，逐指令路径上**一个字节都不多读**——
  // 预算靠 `ci.trap` 这个已经存在的闸门进场（`trace_call` 里 `hookmask != 0`
  // 改成 `hookmask != 0 || budget_armed`）。备选方案是"每条指令多一次自减+
  // 比较"，那要付给**所有人**；走 trap 则是"只有开了预算的脚本付一次非内联
  // 调用"，引擎档不付。
  //
  // **实测（A/B 交替，同一台机器同一时刻）**：2×10^7 次 `s = s + i`，
  // 改动前 0.547/0.529/0.525/0.521/0.529，改动后 0.526/0.533/0.537/0.523/0.533
  // ⇒ 均值 0.5302 vs 0.5304，**测不出差别**（基线约 3.1ns/指令 ≈ 320 Mips）。
  // 记一下方法：第一版单跑三次得到 0.574–0.612，看着像"贵了 12%"，差点据此
  // 去改设计——那是**刚跑完构建的机器噪声**。单跑的数字不能用来判性能。
  /// **SIGINT（Ctrl-C）请求**。异步信号处理器只写这一个字，别的什么都不碰。
  ///
  /// 参考的 `laction` 在处理器里 arm 一个计数钩子——那要**遍历 CallInfo 链**
  /// （`settraps`），而链是 `std::deque`：处理器撞上 `push_back` 的中间态就是
  /// UB。本侧改成"处理器只翻一个原子标志，逐指令路径自己看"，处理器里没有
  /// 任何函数调用、没有任何容器访问。
  ///
  /// **为什么不能学参考去 arm `trap`**：实测"全程挂 trap"（让 `trace_exec`
  /// 每指令跑一次）贵 16%（0.547s → 0.637s，2×10^7 次循环）。本侧 `ci.trap`
  /// 的语义就是"每条指令进 `trace_exec`"，所以把中断折进 `trap` 等于让所有人
  /// 替 Ctrl-C 付 16%——参考能这么干是因为它的 trap 检查是寄存器里的一个位，
  /// 且钩子分发就在 `luaV_execute` 里，不额外多一次分发。
  ///
  /// **订正（2026-11-04，债-P4 称量）**：这里原来写"一个 relaxed 原子读 +
  /// 一个几乎不可能跳的分支，**代价实测为零**"。**那句是错的**，错在把
  /// "测不出差别"当成了"代价为零"：当时那次 A/B（5 轮，0.521–0.537s）的
  /// **噪声底就有 ~3%**，而这项的真实代价恰好也是 3% 量级——低于噪声底的
  /// "零"不是零，是没有分辨力。改用确定性的指令计数称（`tools/perf/ablate.py`，
  /// 骨架 = 每次迭代恰好 1 条字节码）：这一项**每条字节码 4 条机器指令**，
  /// 占"本侧比参考多出来的 103 条"的 **3.9%**。
  /// ⇒ 结论没变（该常开、该用原子标志），但**账要记对**：它不是免费的，
  /// 而正确的省法不是"少轮询一次"，是**和循环头另外 4 个检查一起折成
  /// 一个标志**（见 PLAN 债-P4），折完它的边际代价才是真的零。
  std::atomic<bool> interrupt_requested{false};
  // 信号处理器里只做一次 store。**非 lock-free 的 atomic 会在处理器里取锁**，
  // 那是死锁的直接来源（处理器打断的正是持锁的那段代码）。编译期钉死。
  static_assert(std::atomic<bool>::is_always_lock_free);

  std::int64_t budget = 0;
  /// `set_budget` 那一次的起点，只为算"消耗了多少"（诊断）。**不逐指令累加**：
  /// 逐指令路径上多一次自增就是给所有人加钱，而减法在冷路径上免费。
  std::int64_t budget_start = 0;
  /// 正在计数。耗尽、或已进入展开（`budget_tripped`）时置 false ——
  /// **展开期必须停止计数**，否则 `__close` 自己会再撞一次上限，
  /// 于是"清理"变成第二次错误，永远清不干净。
  bool budget_armed = false;
  /// 本次宿主入口已耗尽。**只有宿主重新发预算时才清**（`set_budget`）。
  /// 它是"脚本接不住"这件事的唯一载体：投递点查它，而不是查异常里的
  /// reason —— 因为错误可能已经被 `__close` 换过一手，reason 传不过去，
  /// 而"耗尽"这个事实与错误对象无关。
  bool budget_tripped = false;

  /// 开/关本次宿主入口的指令预算（`n < 0` = 关，引擎档默认就是关）。
  /// **同时清 `budget_tripped`**：这就是"按帧 replenish"的唯一出口——宿主每帧
  /// 进脚本之前调一次，上一帧的耗尽状态不会漏到这一帧。
  /// 已经站在栈上的 Lua 帧要补 trap（与 `set_hooks` 的 settraps 同一个理由：
  /// 不补的话，本层剩下的代码一条都不计）。
  void set_budget(std::int64_t n) {
    budget_armed = n >= 0;
    budget = n;
    budget_start = n;
    budget_tripped = false;
    if (!budget_armed) return;
    for (CallInfo& c : cur->thread.cis)
      if (!c.is_c) c.trap = true;
  }
  /// 本次入口已消耗的指令数（诊断用；预算关掉时返回 0）。
  std::int64_t budget_used() const {
    return budget_armed ? budget_start - budget : 0;
  }

  /// 记一条契约。**同名按"后者覆盖前者、位置保持"处理**，因为脚本能调到的
  /// 就是 `globals[name]` 里那一个——清单必须描述**实际可调用**的东西，
  /// 而不是历史上注册过几次。
  void record_contract(ContractFn f) {
    for (auto& e : contract_fns)
      if (e.name == f.name) { e = std::move(f); return; }
    contract_fns.push_back(std::move(f));
  }
  /// 方法/close 这类"先借全局注册、再搬进方法表"的临时函数不该出现在
  /// 契约清单里（清单是脚本可调名字的真相源，`__method_0` 不是）。注册完
  /// 临时项后立刻弹掉它；方法进契约是另一件事，见 PLAN 的缺口。
  void pop_contract() {
    if (!contract_fns.empty()) contract_fns.pop_back();
  }
  /// 契约清单的 JSON（`ffi_host --dump-contract` 的唯一输出）。
  /// 只用标准库手写：字段顺序固定、无哈希迭代 ⇒ 两次 dump 逐字节相同。
  std::string contract_json() const;

  /// 借用 epoch（ADR-0015 决策 4）。**每次从宿主进入一次顶层 Lua 执行就 +1**：
  /// 借用值记着创建时的 epoch，解引用时比一次整数。于是"脚本把借用存下来、
  /// 下一帧再用"变成报错，而不是读垃圾；同一帧内 `apply(world.transform(e))`
  /// 这种写法完全正常（中间没有回到宿主）。
  /// 为什么不是"每次 extern 返回都 +1"：那样 `apply(world.transform(e))` 里
  /// 内层刚造出来的句柄，在外层取参数时就已经过期了——机制会废掉用法。
  std::uint32_t borrow_epoch = 1;
  /// 顶层进入时推 epoch。判据是"当前线程没有活的 CallInfo"：库函数里的
  /// pcall/元方法回调都在帧内，不会误推。
  void bump_borrow_epoch_if_top() {
    if (cur->thread.cis.empty()) ++borrow_epoch;
  }

  /// 把 `globals` 表里**当前存在的**字符串键全部收进 `out`。
  ///
  /// 这是严格模式"预声明名单"的**唯一来源**（ADR-0011 §91 说"名单是方言规格，
  /// 启动时与 openlibs 一致性断言"——**推导比断言更强：根本没有第二份名单可以
  /// 漂移**，AGENTS §4"推导值不落盘"的同一条）。
  ///
  /// 三个后果都是刻意的：
  ///   · 开了哪些库 ⇒ 能免声明用哪些名字。将来 `libs::open` 做逐库裁剪
  ///     （M6 追加项 ①，外部脚本档不给 io/os/debug）时**这里自动跟上**，
  ///     不会出现"类型检查放过 `io.open`、运行时没有 io"。
  ///   · CLI 建完 `arg` 再调它 ⇒ `arg` 自然在名单里（DIALECT §2.4 / §6 要的
  ///     "`arg` 在主 chunk 预声明"，此前**根本没实现**，实测严格模式下
  ///     `arg` 直接 not declared，而 DIALECT 与 ADR-0011 都写着它有）。
  ///   · `require` 出来的模块名**不在**名单里（那是运行期写全局，不是声明）。
  ///     脚本要免声明用它得写 `global foo`——与参考的 `_ENV` 语义无冲突，
  ///     因为名单只影响**编译期**的报错，不改任何运行期可观测行为。
  void collect_global_names(std::set<std::string>& out) const {
    Value key;  // key = nil ⇒ 取第一个
    Value nk, nv;
    while (gc_.t_next(globals, key, nk, nv)) {
      if (is_string(&nk))
        out.insert(std::string(obj::gco2ts(gc_value(&nk))->view()));
      key = nk;
    }
  }

  /// 注册一个外部类型。**重名当场炸**：短名唯一是 ADR-0015 决策 1 的硬要求，
  /// 而"后注册覆盖先注册"会让行为取决于插件加载顺序。
  std::uint32_t register_extern_type(std::string_view name, bool scalar,
                                     std::uint32_t size = 0,
                                     bool boxed = false,
                                     bool owned = false,
                                     bool shared = false) {
    for (const auto& t : extern_types) {
      if (t.name == name) {
        std::fprintf(stderr,
                     "lua: 外部类型短名重复注册：'%s'（名字必须全局唯一）\n",
                     std::string(name).c_str());
        std::abort();
      }
    }
    ExternType t;
    t.name = std::string(name);
    t.scalar = scalar;
    t.size = size;
    t.boxed = boxed;
    t.owned = owned;
    t.shared = shared;
    extern_types.push_back(std::move(t));
    ++extern_revision;
    return static_cast<std::uint32_t>(extern_types.size());  // id 从 1 起
  }
  void bind_extern_type(std::type_index ti, std::uint32_t id) {
    extern_type_ids[ti] = id;
  }
  std::uint32_t extern_type_id(std::type_index ti) const {
    const auto it = extern_type_ids.find(ti);
    return it == extern_type_ids.end() ? 0u : it->second;
  }
  const FieldInfo* find_extern_field(std::uint32_t id,
                                     std::string_view name) const {
    if (id == 0 || id > extern_types.size()) return nullptr;
    for (const auto& f : extern_types[id - 1].fields)
      if (f.name == name) return &f;
    return nullptr;
  }
  /// 方法表：`w:inc()` 的查找面。字段优先、方法其次（字段是数据，方法是
  /// 行为；同名时字段胜出，避免注册顺序决定行为）。
  void add_extern_method(std::uint32_t id, std::string_view name,
                         const Value& fn) {
    if (id == 0 || id > extern_types.size()) return;
    ExternType& t = extern_types[id - 1];
    if (t.methods == nullptr) {
      t.methods = gc_.new_table(0, 4);
      // **赋值后立刻有根**：`mark_roots_vm` 会标它。`t_set` 可能分配/触 GC，
      // 所以必须在它之前把裸指针挂进注册项（就是这一行）。
    }
    Value k;
    set_str(&k, name);
    gc_.t_set(t.methods, k, fn);
  }
  const Value* find_extern_method(std::uint32_t id, std::string_view name) {
    if (id == 0 || id > extern_types.size()) return nullptr;
    obj::Table* t = extern_types[id - 1].methods;
    if (t == nullptr) return nullptr;
    Value k;
    // 名字通常已经是 interned 短串（来自脚本的 key），`set_str` 命中现有项，
    // 不新建字符串；首次遇到时最多做一次表查找/插入。GC 非移动 ⇒ 返回的
    // Value* 在本次 `__index` 调用内稳定。
    set_str(&k, name);
    return gc_.t_get(t, k);
  }
  void add_extern_field(std::uint32_t id, FieldInfo f) {
    extern_types[id - 1].fields.push_back(std::move(f));
    ++extern_revision;
  }
  /// 元表由 lua.ffi 建（它才知道 __index/__newindex 是哪两个函数），
  /// 建好立刻存进注册表 ⇒ 从这一刻起它就是根。
  void set_extern_meta(std::uint32_t id, obj::Table* t) {
    extern_types[id - 1].meta = t;
    ++extern_revision;
  }
  obj::Table* extern_meta(std::uint32_t id) const {
    if (id == 0 || id > extern_types.size()) return nullptr;
    return extern_types[id - 1].meta;
  }
  std::uint32_t extern_type_size(std::uint32_t id) const {
    if (id == 0 || id > extern_types.size()) return 0;
    return extern_types[id - 1].size;
  }
  bool extern_type_boxed(std::uint32_t id) const {
    if (id == 0 || id > extern_types.size()) return false;
    return extern_types[id - 1].boxed;
  }
  bool extern_type_owned(std::uint32_t id) const {
    if (id == 0 || id > extern_types.size()) return false;
    return extern_types[id - 1].owned;
  }
  bool extern_type_shared(std::uint32_t id) const {
    if (id == 0 || id > extern_types.size()) return false;
    return extern_types[id - 1].shared;
  }
  std::string_view extern_type_name(std::uint32_t id) const {
    if (id == 0 || id > extern_types.size()) return "extern";
    return extern_types[id - 1].name;
  }

  /// 值感知的类型名：`TEXTERN` 走注册表，其余委托静态版本。
  /// 为什么必须替换错误消息里的 `VM::typename_of(v.tt)`：静态版本没有 VM，
  /// 不可能知道"这个 id 叫什么"，只能回 "extern"——那会让
  /// `attempt to call a extern value` 这种消息失去全部诊断价值。
  std::string_view typename_of(const Value& v) const {
    const std::uint8_t nv = tt::novariant(v.tt);
    if (nv == tt::TEXTERN || nv == tt::TEXTERN_OWNED ||
        nv == tt::TEXTERN_SHARED)
      return extern_type_name(v.type_id);
    // 变体（标量/聚合体）不影响类型名，所以判 novariant 而不是 ==
    return typename_of(v.tt);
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
    return std::string(typename_of(o));
  }
  obj::Table* metatable_of(const Value& o) {
    switch (tt::novariant(o.tt)) {
      case tt::TTABLE: return obj::gco2t(gc_value(&o))->metatable;
      case tt::TUSERDATA:
        // **全 userdata 用的是对象自带的元表，不是按类型共享的那张**
        // （ltm.c:77 `luaT_gettmbyobj` 与 lapi.c:815 `lua_getmetatable` 两处同规）。
        // 漏掉这一格的话它会掉进下面的 default，去读"按类型"的 `mt[TUSERDATA]`
        // ——那是字符串共享元表的机制。后果不是崩，是**安静地错**：
        // `getmetatable(io.open(...))` 交回 nil、`f:read()` 找不到 `__index`，
        // 而 `debug.setmetatable(ud, mt)` 会给**所有** userdata 装上同一张元表。
        return obj::gco2u(gc_value(&o))->metatable;
      case tt::TSTRING: return mt[tt::TSTRING];  // 字符串共享元表
      case tt::TEXTERN:
      case tt::TEXTERN_OWNED:
      case tt::TEXTERN_SHARED:
        // 外部值按**类型 id** 共享元表（同字符串按类型共享那张的思路）。
        // 没有这一格它会掉进 default 去读 `mt[12]`——那是个恒空的槽，
        // 后果不是崩，是 `t.x` 安静地报 "attempt to index a Transform value"。
        return extern_meta(o.type_id);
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

  // ---------- 对象工厂（luaF_new*closure / luaF_newproto / lua_newthread） ----------
  // 一律经 Collector 分配：对象生死由收集器决定，VM 不再持有它们。
  Closure* new_lua_closure(const RProto* p) {
    Closure* cl = gc_new<Closure>(gc_, kTtLCL, p, p->src->upvalues.size());
    // cl->p 这一格参考也上屏障（lparser.c:2180 / lundump.c:414
    // `luaC_objbarrier(L, cl, cl->p)`）：闭包可能是老对象而 proto 是新的
    // （加载期分代周期跑在一半构造好的 proto 上，见 lua.load 的注释）。
    gc_.barrier_gc(reinterpret_cast<GCObject*>(cl),
                   reinterpret_cast<GCObject*>(const_cast<RProto*>(p)));
    return cl;
  }
  Closure* new_c_closure(CFn f, std::span<const Value> ups) {
    Closure* cl = gc_new<Closure>(gc_, kTtCCL, f, ups.size());
    for (std::size_t i = 0; i < ups.size(); i++) cl->upvalues[i] = ups[i];
    return cl;
  }
  UpVal* new_upval() { return gc_new<UpVal>(gc_, kTtUpval); }
  Coroutine* new_coroutine() { return gc_new<Coroutine>(gc_, tt::VTHREAD); }
  RProto* new_rproto() { return gc_new<RProto>(gc_, kTtProto); }

  /// luaF_findupval：同槽复用
  UpVal* find_upval(int slot) {
    for (UpVal* uv : cur->thread.openupvals)
      if (uv->p_slot == slot) return uv;
    UpVal* uv = new_upval();
    uv->owner = &cur->thread;
    uv->p_slot = slot;
    auto pos = cur->thread.openupvals.begin();
    while (pos != cur->thread.openupvals.end() && (*pos)->p_slot < slot) ++pos;
    cur->thread.openupvals.insert(pos, uv);
    // 参考 luaF_findupval 不显式标色：新建的开态上值是白的，但它所属线程每轮
    // 原子阶段都被重扫（traversethread 退回 grayagain），届时被标。
    return uv;
  }
  /// luaF_closeupval：level 及以上全部关闭（值从栈槽拷贝）
  int close_upvals(int level) {
    return do_close_upvals(
        cur->thread.openupvals, level, [this](int sl) { return s(sl); },
        [this](UpVal* uv, const Value& v) {
          gc_.close_upval(reinterpret_cast<GCObject*>(uv), v);
        });
  }

  // ---------- 调用（luaD_call / luaD_pcall 形态） ----------
  /// C 调用深度守卫（参考 nCcalls + LUAI_MAXCCALLS）。**协程续跑也算一级**：
  /// yield 抛出会解退 call() 的守卫（原生帧确实没了），但 resume 续跑是新的
  /// 嵌套 C 级入口，不计数就会让"嵌套 resume 链"逃逸限深、直接打爆原生栈。
  struct CCallGuard {
    VM& v;
    explicit CCallGuard(VM& vm) : v(vm) {
      ++v.c_calls;
      if (std::getenv("LUACPP_DBG_CC") && v.c_calls % 10 == 0)
        std::fprintf(stderr, "CC %d\n", v.c_calls);
      // luaE_checkcstack（ldo.c:376-386）的三档：
      //   == 200 → "C stack overflow"（还能跑 msgh，下一层可能再溢出）
      //   201..219 → **放行**（给错误处理留余量）
      //   >= 220 → 直接 errerr（"error in error handling"，不再跑 msgh）
      if (v.c_calls >= kMaxCCalls) {
        if (v.c_calls == kMaxCCalls) {
          --v.c_calls;
          v.error("C stack overflow");
        } else if (v.c_calls >= kMaxCCalls / 10 * 11) {
          --v.c_calls;
          v.errerr();
        }
      }
    }
    CCallGuard(const CCallGuard&) = delete;
    CCallGuard& operator=(const CCallGuard&) = delete;
    ~CCallGuard() { --v.c_calls; }
  };

  /// **不可 yield 区**（参考 luaD_callnoyield 给 nCcalls 高 16 位置位）。
  /// RAII：报错展开也必须把计数还原，否则整个线程从此再也 yield 不了。
  /// 判据面：`coroutine.isyieldable()` 与 "attempt to yield across a C-call
  /// boundary"（`c_yield` 读同一个计数）。
  struct NoYieldGuard {
    Thread& t;
    explicit NoYieldGuard(VM& vm) : t(vm.cur->thread) { ++t.n_noyield; }
    NoYieldGuard(const NoYieldGuard&) = delete;
    NoYieldGuard& operator=(const NoYieldGuard&) = delete;
    ~NoYieldGuard() { --t.n_noyield; }
  };

  /// `lua_call` 的对应物：**不可让出的 C 边界**。5.5 起 `luaD_call` 自己就传
  /// `nyci`（ldo.c:777-787），所以库函数回调 Lua 时 yield 一律报
  /// "attempt to yield across a C-call boundary"（table.sort 的比较器、
  /// string.gsub 的替换函数、各元方法……）。**要允许 yield 的调用点用
  /// `callk`**，并且必须已经在所属 CI 上挂好续延——否则 resume 回来时
  /// `run_c` 只能把 C 函数从头再跑一遍（详见 CallInfo::cont）。
  int call(int func, int narg, int nresults) {
    bump_borrow_epoch_if_top();
    CCallGuard guard{*this};
    NoYieldGuard nog{*this};
    return call_fn(*this, func, narg, nresults);
  }
  /// `lua_callk` / `lua_resume` 那一类**可让出**的调用（参考 `ccall(..., nny=0)`）。
  /// 调用者负责在 CI 上 arm 续延（`arm_cont`），或者本身就是 resume 的入口。
  int callk(int func, int narg, int nresults) {
    bump_borrow_epoch_if_top();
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
                          CallInfo* self = nullptr, int errfunc = -1) {
    bump_borrow_epoch_if_top();
    // 参考 luaD_pcall（ldo.c:1087/1093）：进保护点前存 allowhook，出错时还原。
    // 这条不是可有可无：钩子里报错会**跳过** call_hook 尾部的 allowhook=true
    // （参考靠 longjmp 天然跳过），没有保护边界上的这次还原，一次钩子报错
    // 之后本线程从此再也收不到钩子事件（官方 db.lua 的"钩子里报错"那几段
    // 紧接着还要继续用钩子，就是靠它）。
    const bool old_allowhook = cur->thread.allowhook;
    // 参考 luaD_pcall：`L->errfunc = ef`（msgh 的栈槽号；-1 = 没有）。
    // 保护帧记下旧值——yield 之后本函数的 C++ 栈没了，续延路径要靠
    // `CallInfo::old_errfunc` 还原。
    const int old_errfunc = cur->thread.errfunc;
    cur->thread.errfunc = errfunc;
    if (self != nullptr) self->old_errfunc = old_errfunc;
    try {
      // **可让出**：参考 lua_pcallk/lua_xpcallk 的保护点不置 nny，yield 从
      // 这里穿过去由 `CallInfo::cont` 收尾（M5c-2 的机制）。`__gc` 那条路
      // 自带 NoYieldGuard，所以这里放宽不会让 `__gc` 里能 yield。
      callk(func, narg, nresults);
      cur->thread.errfunc = old_errfunc;
      return {};
    } catch (const Raise& r) {
      // yield 穿过本保护点：不转错误、不跑 closeprotected，原样上抛给
      // resume；调用方（pcall）负责把续延挂到自己 CI 上待收尾（M5c-2）。
      if (raw_unwind(r.reason)) throw;
      cur->thread.allowhook = old_allowhook;
      // 参考 luaD_pcall → luaD_closeprotected → luaF_close：**先关上值，再关
      // tbc**（lfunc.c:230）。漏了上值这一半，错误展开后闭包读到的还是那个
      // 已经被复用的栈槽——closure.lua:147 的 `b('get')` 实测返回 nil，
      // 参考是 'xuxu'（`pcall(f, 4)` 之后再用 b）。
      close_upvals(func);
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
      // **参照 luaD_pcall 的次序**：errfunc 要等 closeprotected 跑完才还原
      // （参考在这一段里仍然让 __close 的错误走 msgh）。
      cur->thread.errfunc = old_errfunc;
      // 错误被这个保护点吃住了（线程还活着）⇒ 展开快照作废。
      //
      // **先把错误值搬进 C++ 局部，再收栈。** `errerr` 的载荷放在
      // ERRORSTACKSIZE 那个预留槽（见 VM::errerr），而 shrink_stack 会把栈
      // 收到 kMaxStack 以下——先收再读就是越界读。搬出来之后到
      // `s(func) = err` 之间没有任何会调 Collector 的操作（只有 vector 的
      // resize），所以这个 Value 不会在没根的状态下被回收。
      const Value err = s(eslot);
      clear_unwind();
      // **次序照抄参考 luaD_pcall（ldo.c:1092-1094）**：closeprotected →
      // seterrorobj（值搬到 func、**top 收回到 func+1**）→ shrinkstack。
      // 收栈必须按**收回后的** inuse 算：先收栈再降 top 的话，inuse 还停在
      // 溢出的高度，于是栈永远收不回去——实测第二次 "stack overflow" 的
      // 计数从 999966 变成 1000166（errors.lua 的三次重复）。
      s(func) = err;
      top() = func + 1;
      shrink_stack();  // luaD_pcall：错误处理后收回错误额外区
      ensure(func + 1);  // 收栈不会切掉 func（inuse 从 func+1 起算），这里是保险
      return std::unexpected(Error{SlotIndex{func}, r.reason});
    }
  }
};

/// 契约清单的 JSON。手写而不用库，是为了**两次 dump 逐字节相同**：字段顺序
/// 固定、不迭代任何哈希容器（`contract_fns` / `extern_types` 都是 vector，
/// 按注册序）。清单要进版本库比对、要喂给仓库外的校验器，能 diff 是硬需求。
inline std::string VM::contract_json() const {
  // 转义按 JSON 最小集。名字来自 C++ 标识符，但读清单的工具在仓库外，
  // 不能假设它一定安全。
  auto esc = [](std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string o;
    for (const char c : s) {
      const auto u = static_cast<unsigned char>(c);
      if (c == '"' || c == '\\') { o += '\\'; o += c; }
      else if (u == '\n') o += "\\n";
      else if (u == '\r') o += "\\r";
      else if (u == '\t') o += "\\t";
      else if (u < 0x20) { o += "\\u00"; o += kHex[u >> 4]; o += kHex[u & 15]; }
      else o += c;
    }
    return o;
  };
  auto strs = [&](const std::vector<std::string>& v) {
    std::string o = "[";
    for (std::size_t i = 0; i < v.size(); i++) {
      if (i) o += ',';
      o += '"'; o += esc(v[i]); o += '"';
    }
    return o + ']';
  };
  auto num = [](std::uint64_t n) {
    std::string o;
    do { o.insert(o.begin(), static_cast<char>('0' + n % 10)); n /= 10; } while (n);
    return o;
  };

  std::string j = "{\"contract\":1,\"types\":[";
  for (std::size_t i = 0; i < extern_types.size(); i++) {
    const ExternType& t = extern_types[i];
    if (i) j += ',';
    j += "{\"name\":\"" + esc(t.name) + "\",";
    j += t.scalar ? "\"kind\":\"scalar\"" : "\"kind\":\"aggregate\"";
    // 所有权档也进清单：Lua 侧 `type()` 仍是短名，但宿主的校验器/文档能
    // 区分 value / owned / shared；消费方不认识的字段会被忽略（向后兼容）。
    j += ",\"ownership\":\"";
    if (t.scalar) j += "scalar";
    else if (t.boxed) j += "value";
    else if (t.owned) j += "owned";
    else if (t.shared) j += "shared";
    else j += "aggregate";
    j += '"';
    // **`size` 只在按值聚合体上有意义**：`register_extern_type` 只有
    // `Aggregate<T>` 传 sizeof(T)，标量与"只可借用"的类型（Borrowable）留 0。
    // 消费方别把 0 读成"零字节对象"——它的意思是"没记"。（要真尺寸就去问 C++，
    // 那正是将来 libclang 生成器接管的事，见 PLAN 的 FFI 缺口表第 8 条。）
    j += ",\"size\":" + num(t.size) + ",\"fields\":[";
    static constexpr const char* kFieldKind[] = {"integer", "number", "float",
                                                 "boolean", "extern"};
    for (std::size_t k = 0; k < t.fields.size(); k++) {
      const FieldInfo& f = t.fields[k];
      if (k) j += ',';
      j += "{\"name\":\"" + esc(f.name) + "\",\"kind\":\"";
      j += f.kind < 5 ? kFieldKind[f.kind] : "?";
      j += '"';
      // 字段类型也展开成名字（同一来源）：校验器要能判断 `b.pos.x` 这一路
      if (f.kind == FieldInfo::Extern)
        j += ",\"type\":\"" + esc(extern_type_name(f.type_id)) + '"';
      j += '}';
    }
    j += "]}";
  }
  j += "],\"functions\":[";
  for (std::size_t i = 0; i < contract_fns.size(); i++) {
    const ContractFn& f = contract_fns[i];
    if (i) j += ',';
    j += "{\"name\":\"" + esc(f.name) + "\",\"arity\":" + num(f.params.size());
    j += ",\"params\":" + strs(f.params);
    j += ",\"returns\":" + strs(f.returns);
    j += f.may_fail ? ",\"may_fail\":true" : ",\"may_fail\":false";
    j += ",\"error\":\"" + esc(f.error) + '"';
    j += f.invalidates_borrows ? ",\"invalidates_borrows\":true"
                               : ",\"invalidates_borrows\":false";
    j += f.has_context ? ",\"has_context\":true" : ",\"has_context\":false";
    j += '}';
  }
  j += "],\"methods\":[";
  for (std::size_t i = 0; i < contract_methods.size(); i++) {
    const ContractMethod& m = contract_methods[i];
    if (i) j += ',';
    j += "{\"owner\":\"" + esc(m.owner) + "\",\"name\":\"" + esc(m.name) +
         "\",\"arity\":" + num(m.params.size());
    j += ",\"params\":" + strs(m.params);
    j += ",\"returns\":" + strs(m.returns);
    j += m.may_fail ? ",\"may_fail\":true" : ",\"may_fail\":false";
    j += ",\"error\":\"" + esc(m.error) + '"';
    j += m.invalidates_borrows ? ",\"invalidates_borrows\":true"
                               : ",\"invalidates_borrows\":false";
    j += '}';
  }
  return j + "]}";
}

// ============================================================
// 收集器扩展点（M5b-2a）
// 依赖方向 core←obj←gc←state 让 gc 认得 tt（常量在 core）却认不得本模块的
// struct。参考在 lgc.c 里按 tt 直接访问字段；本侧把这些访问包成下面这组
// 无捕获函数，装配期经 Collector::set_ext 注入。结构性决策（谁该是灰的、
// 线程要重回 grayagain、开态上值不定黑）全部留在 gc 里——它们只需要 tt。
// ============================================================

/// objsize（lgc.c:113）。参考把柔性数组一并算入（sizeLclosure(n) 等）；
/// 本侧 vector 的堆块另计，这里只算对象本体——只影响步长按量，不影响生死。
inline std::int64_t ext_objsize(const GCObject* o) {
  switch (o->tt) {
    case tt::VLCL:
    case tt::VCCL:
      return sizeof(Closure);
    case tt::VUPVAL:
      return sizeof(UpVal);
    case tt::VTHREAD:
      return sizeof(Coroutine);
    case tt::VPROTO:
      return sizeof(RProto);
    default:
      return 0;
  }
}

/// remarkupvals 的"每个死线程那一半"：把开态上值标上（VUPVAL 的 traverse
/// 会连槽值一起标）。参考只标值不标上值对象——本侧必须连对象一起标，因为
/// 老闭包不会在 minor 里重新遍历，没人再标它。
inline void ext_mark_upvals(gc::Collector& c, GCObject* o) {
  auto* co = static_cast<Coroutine*>(o);
  for (UpVal* uv : co->thread.openupvals) {
    // 参考 remarkupvals：**只有本轮已访问过的上值**（!iswhite）才重标它的
    // 槽值。白上值（线程和上值本轮都已死）不标——否则"死协程里刚建的可终结
    // 对象"会被这里强行救活，gc.lua:527-546 的 `assert(collected)` 就永远等
    // 不到终结器（实测：无条件标值让 gc 从绿变红）。
    if (uv->is_open() && !c.white_of(reinterpret_cast<GCObject*>(uv)))
      c.mark(&uv_ref(uv));
  }
}

/// getgclist（lgc.c:163）。走到 UpVal 就是 bug：开态恒灰不入链、闭态恒黑，
/// 参考的 getgclist 同样没有它的分支（lobject.h:680 的 UpVal 没有 gclist）。
inline GCObject** ext_gclist(GCObject* o) {
  switch (o->tt) {
    case tt::VLCL:
    case tt::VCCL:
      return &static_cast<Closure*>(o)->gclist;
    case tt::VTHREAD:
      return &static_cast<Coroutine*>(o)->gclist;
    case tt::VPROTO:
      return &static_cast<RProto*>(o)->gclist;
    default:
      assert(!"getgclist on a type without gclist");
      return nullptr;
  }
}

/// traversethread（lgc.c:695）。
inline std::int64_t traverse_thread(gc::Collector& c, Coroutine* co) {
  Thread& th = co->thread;
  if (th.stack.empty()) return 0;  // 栈还没建好（参考同判据）
  for (int i = 0; i < th.top; i++) c.mark(&th.stack[i]);
  for (UpVal* uv : th.openupvals) c.mark(uv);  // 开态上值不可回收
  // 本侧特有的两个根（参考的线程遍历只有上面两件事）：
  //   * CallInfo::cont_errval —— Stage 3 刻意把它存在 CI 里而不是栈上
  //     （见该字段注释：它必须放在待关变量之上，而那个位置随便一次 push
  //     就冲掉了），所以栈遍历盖不到它；
  //   * CallInfo::p —— CI 直接持一个可回收的 RProto*。
  for (CallInfo& ci : th.cis) {
    c.mark(&ci.cont_errval);
    c.mark(const_cast<RProto*>(ci.p));
  }
  c.mark(&co->body);  // 首次 resume 要调的函数
  c.mark(&co->err);   // 死时错误值（coroutine.close 要原样交回）
  if (c.in_atomic()) {
    // 最终遍历：把 top 以上的死切片清成 nil（参考 setnilvalue2s）。不清的话
    // 那里留着的是"已经不会被标记"的指针——对象随后被释放，而 VM 只要有一次
    // 越顶读就是 use-after-free。
    // **但"死"的判据不是 `top`**：挂起协程的局部变量可以停在 top 之上，由
    // **开态上值**指着（`local x` 被内层闭包捕获，yield 时 top 退回 yield 的
    // 实参区）。参考的 traversethread 只标 [0, top)，而开态上值自己的
    // `markvalue(uv->v.p)` 会把那个槽连同它的值标上——所以这里也必须把它们
    // 当作活区：否则 genc 的 `x = {123}` 会被这一扫抹成 nil
    // （gengc.lua:83-105 的现场）。
    std::size_t keep = static_cast<std::size_t>(th.top);
    if (!th.openupvals.empty()) {
      const int up = th.openupvals.back()->p_slot;  // 升序，最后一个最高
      if (up >= 0 && static_cast<std::size_t>(up + 1) > keep)
        keep = static_cast<std::size_t>(up + 1);
    }
    // 待关变量也一样：`<close>` 是帧里的局部，OP_CLOSE/OP_RETURN 之前 top 可能
    // 还没盖到它；把它清了，`call_close` 拿到 nil 去查 `__close` 就是
    // `*nullptr`（locals.lua 的 "testing errors in __close" 实测 SIGSEGV）。
    if (!th.tbclist.empty()) {
      const int tbc = th.tbclist.back();  // 升序
      if (tbc >= 0 && static_cast<std::size_t>(tbc + 1) > keep)
        keep = static_cast<std::size_t>(tbc + 1);
    }
    for (std::size_t i = keep; i < th.stack.size(); i++)
      set_nil(&th.stack[i]);
  }
  return 1 + th.top;
}

/// reallymarkobject（lgc.c:339）与 propagatemark（lgc.c:727）里属于本模块的
/// 那半边：标这个对象的全部直接引用，返回扫描的槽数（步长按量计费）。
inline std::int64_t ext_traverse(gc::Collector& c, GCObject* o) {
  switch (o->tt) {
    case tt::VUPVAL:  // 只标值；定色（开态留灰/闭态转黑）由 gc 做
      c.mark(&uv_ref(static_cast<UpVal*>(o)));
      return 1;
    case tt::VLCL: {
      auto* cl = static_cast<Closure*>(o);
      c.mark(const_cast<RProto*>(cl->p));  // 建到一半时可为空（markobjectN）
      for (UpVal* uv : cl->upvals) c.mark(uv);
      return 1 + static_cast<std::int64_t>(cl->upvals.size());
    }
    case tt::VCCL: {
      auto* cl = static_cast<Closure*>(o);
      for (Value& v : cl->upvalues) c.mark(&v);
      return 1 + static_cast<std::int64_t>(cl->upvalues.size());
    }
    case tt::VPROTO: {
      auto* p = static_cast<RProto*>(o);
      for (Value& v : p->k) c.mark(&v);  // 常量表里的串只有这条路径能保住
      for (const RProto* sub : p->p) c.mark(const_cast<RProto*>(sub));
      return 1 + static_cast<std::int64_t>(p->k.size() + p->p.size());
    }
    case tt::VTHREAD:
      return traverse_thread(c, static_cast<Coroutine*>(o));
    default:
      assert(!"unhandled collectable type in traverse");
      return 0;
  }
}

/// freeobj（lgc.c:836）里属于本模块的半边：析构 C++ 成员，再释放对象本体。
inline void ext_destroy(gc::Collector& c, GCObject* o) {
  switch (o->tt) {
    case tt::VUPVAL: {
      auto* uv = static_cast<UpVal*>(o);
      // luaF_unlinkupval（lfunc.c:186，由 freeobj 的 LUA_VUPVAL 分支在 lgc.c:831
      // 调用）：**开态上值被释放时必须从所属线程的表里把自己摘掉**。allgc 是
      // 逆创建序，上值通常比它的线程先死；不摘链的话线程释放时
      // do_close_upvals 会读已释放的上值——asan 实测 heap-use-after-free，
      // 4000 例语料里 121 例命中，而**值比对型单测一个都抓不到**（读回来的
      // 常常还是旧值）。
      // owner 在这里一定还有效：is_open 蕴含"它的线程还没被释放"，因为释放
      // 线程前会先闭合该线程的全部开态上值（下面 VTHREAD 分支）。
      if (uv->is_open() && uv->owner != nullptr) {
        auto& v = uv->owner->openupvals;
        v.erase(std::remove(v.begin(), v.end(), uv), v.end());
      }
      uv->~UpVal();
      break;
    }
    case tt::VLCL:
    case tt::VCCL:
      static_cast<Closure*>(o)->~Closure();
      break;
    case tt::VPROTO:
      static_cast<RProto*>(o)->~RProto();
      break;
    case tt::VTHREAD: {
      auto* co = static_cast<Coroutine*>(o);
      // luaE_freethread 先 luaF_closeupval(L, L->stack)：线程死了，但它的开态
      // 上值可能还被别的线程上的活闭包引用。不先把值抄进上值，上值就悬垂在
      // 已释放的栈上。抄完 owner 仍指着这里，但 closed 的上值不会读 owner。
      // 这一支和上面 VUPVAL 的摘链是**一对**：闭合之后本线程的 openupvals
      // 清空，于是"线程已释放但表里还挂着开态上值"这种状态不存在，
      // VUPVAL 分支里那句"is_open 蕴含 owner 有效"才成立。
      Thread& th = co->thread;
      do_close_upvals(th.openupvals, 0,
                      [&th](int sl) { return th.stack[sl]; },
                      [&c](UpVal* uv, const Value& v) {
                        c.close_upval(reinterpret_cast<GCObject*>(uv), v);
                      });
      co->~Coroutine();
      break;
    }
    default:
      assert(!"unhandled collectable type in destroy");
      return;
  }
  c.reallocate(o, static_cast<std::size_t>(ext_objsize(o)), 0);
}

/// restartcollection（lgc.c:440）在本侧的根集 = markobject(mainthread) +
/// markmt + 本侧多出来的 globals/tmname。
/// **不标 cur**：正在跑的协程一定挂在 resumer 栈上那个 resume 的参数槽里，
/// 从主线程沿栈链可达——参考也只标 mainthread，不对当前线程做特殊处理。
inline void mark_roots_vm(gc::Collector& c) {
  VM* vm = static_cast<VM*>(c.ctx());
  if (vm == nullptr || vm->cur == nullptr) return;  // VM 构造中，无物可标
  c.mark(vm->main_co);
  c.mark(vm->globals);   // _ENV：参考放在 l_registry 里，本侧另挂一份
  c.mark(vm->registry);  // l_registry（debug.getregistry 的返回物，_LOADED/
                         // _PRELOAD/_CLIBS 都从它活着）
  c.mark(vm->loaded);   // LOADED 等价物（pushglobalfuncname 的搜索面）
  c.mark(vm->package);  // require 的 searchers 要从这里读 package.path/cpath
  c.mark(vm->preload);
  for (obj::Table* t : vm->mt) c.mark(t);
  // 外部类型的共享元表与方法表：C++ 侧只存裸指针，不标根就会被回收
  // （负对照 extern-meta-not-rooted）。方法表是 `w:inc()` 的查找面，漏标
  // 的后果是方法函数被回收 → 冒号调用静默变成 nil。
  for (const auto& et : vm->extern_types) {
    c.mark(et.meta);
    c.mark(et.methods);
  }
  // 宿主侧的 `embed::LuaValue` / `LuaTable` 句柄：C++ 侧只存 Value 副本，
  // 不进 Lua 栈；不标根的话 run 的返回值下一轮 GC 就失效。
  for (const Value& v : vm->host_roots) c.mark(&v);
  // 参考用 luaC_fix 让这 25 个元方法名永不被回收（ltm.c:51）；本侧的等价
  // 做法是当根——效果同为"永不回收"，代价是每轮多标一次。
  for (obj::TString* s : vm->tmname) c.mark(s);
}

/// 紧急回收期间的抬根（`Collector::set_emergency_guard`，缺口 ②/④）。
/// 判据同 ldo.c:455 与 execute 循环头的压力块：**推进 GC 之前把 top 抬到本帧
/// 帧顶**，否则"刚 new 出来还躺在 top 之上槽里"的对象会被当成垃圾收掉。
/// 只在当前帧是 **Lua 帧**时抬：C 帧的 `CallInfo::top` 没人赋值，抬它等于把
/// top 归零，反而制造悬垂（C 函数那一格归锚点管）。
inline int enter_emergency(gc::Collector& col) {
  VM* vm = static_cast<VM*>(col.ctx());
  if (vm == nullptr || vm->cur == nullptr) return -1;
  const auto& cis = vm->cur->thread.cis;
  if (cis.empty() || cis.back().is_c || cis.back().top <= 0) return -1;
  const int saved = vm->top();
  if (saved >= cis.back().top) return -1;  // 已经盖住了，不用抬
  vm->top() = cis.back().top;
  return saved;
}
inline void leave_emergency(gc::Collector& c, int saved) {
  if (VM* vm = static_cast<VM*>(c.ctx()); vm != nullptr) vm->top() = saved;
}

/// 装配（lua.vm::setup 调）：把上面这组接进 Collector。
inline void install_gc_hooks(gc::Collector& c) {
  c.set_ext(gc::Collector::Ext{
      .size = &ext_objsize,
      .gclist = &ext_gclist,
      .traverse = &ext_traverse,
      .upval_open = [](const GCObject* o) {
        return static_cast<const UpVal*>(o)->is_open();
      },
      .mark_upvals = &ext_mark_upvals,
      .destroy = &ext_destroy,
  });
  c.set_roots_fn(&mark_roots_vm);
  c.set_emergency_guard(&enter_emergency, &leave_emergency);
}

}  // namespace lua::state

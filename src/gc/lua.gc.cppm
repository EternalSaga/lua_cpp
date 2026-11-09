module;
#include <cstdio>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <climits>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

export module lua.gc;

import lua.core;
import lua.err;
import lua.obj;

// GC 核心：忠实移植 lgc.c 的三色增量标记-清除（宪法 6）。
// 本增量（M1a）覆盖：颜色/状态机、reallymarkobject、traverse 强表、
// propagate/atomic/sweep、前向/后向屏障、debt 驱动的 step、分配失败注入。
// 分代（age）、弱表/ephemeron、finalizer 是 M1b/M1c 增量，边界见 PLAN §4。
// 这里是 GC 豁免区：裸指针 + 手工链表（宪法 2）。
export namespace lua::gc {

enum class GcError : std::uint8_t { OutOfMemory };

// ---------- 根注册表：RAII 管根，永不拥有对象（宪法 2） ----------
class RootTable {
 public:
  void register_root(void* obj) { roots_.push_back(obj); }
  void unregister_root(void* obj) {
    roots_.erase(std::remove(roots_.begin(), roots_.end(), obj), roots_.end());
  }
  std::size_t root_count() const { return roots_.size(); }
  template <class F>
  void for_each_root(F&& f) const {
    for (void* p : roots_) f(p);
  }

 private:
  std::vector<void*> roots_;
};

template <class T>
class Root {
 public:
  Root(RootTable& table, T* obj) : table_(&table), obj_(obj) {
    table.register_root(obj);
  }
  Root(const Root&) = delete;
  Root& operator=(const Root&) = delete;
  Root(Root&& o) noexcept : table_(o.table_), obj_(o.obj_) { table_ = nullptr; }
  Root& operator=(Root&&) = delete;
  ~Root() {
    if (table_ != nullptr) table_->unregister_root(obj_);
  }
  T* get() const { return obj_; }

 private:
  RootTable* table_;
  T* obj_;
};

// ---------- 颜色（lgc.h 宏 → inline 函数，字段布局见 lua.core::color） ----------
inline bool iswhite(const GCObject* o) { return o->marked & color::WHITEBITS; }
inline bool isblack(const GCObject* o) { return o->marked & color::BLACK; }
inline bool isgray(const GCObject* o) {
  return !(o->marked & (color::WHITEBITS | color::BLACK));
}

// ---------- 状态机（lgc.h GCS*） ----------
enum class State : std::uint8_t {
  Pause, Propagate, EnterAtomic, Atomic,
  SweepAllgc, SweepFinobj, SweepTobefnz, SweepEnd, CallFin  // lgc.h 全序
};
inline bool keepinvariant(State s) { return s <= State::Atomic; }
inline bool issweepphase(State s) {
  return s >= State::SweepAllgc && s <= State::SweepEnd;
}

// singlestep 的返回值（lgc.c step2pause/atomicstep/step2minor/CWUFIN）。
// **这三个哨兵必须是负数**，照抄 lgc.c:1612-1614 的 -3/-2/-1。本侧从 M1a 起
// 把它们写成从 0 顺排的 enum，于是 Step2Pause=1、AtomicStep=2、Step2Minor=3，
// 而 singlestep 的正常返回值是"这一步做了几个工作单元"——**1 恰好是最常见的
// 值**（刚跨一个状态、刚推完一个单槽对象）。后果有两条，都是静默的：
//   * `inc_step` 的 `if (r == Step2Pause) break` 在"刚跨一个状态"时就收工，
//     一步只干一个单元的活，一轮收集要几百次 step 才走到 sweep；
//   * `if (r == Step2Minor) return` 在"刚推完一个 3 槽对象"（nsize=1 的表、
//     top=2 的线程）时**假装自己切回了分代 minor**，直接放弃本轮增量。
// 症状是"压力模式下一步进得极慢"，而它慢得像个常数，值比对的测试全绿——
// 直到缺口 ② 的负对照拿它当机关，才发现"摘掉锚点居然不炸"（GC 压根没扫到
// 那一步）。教训：**把机制摘掉应该炸而没炸，先怀疑网，别急着宣布机制多余。**
enum StepResult : int {
  Step2Pause = -3,  ///< 一轮收集结束，回到 Pause
  AtomicStep = -2,  ///< 原子阶段做完了
  Step2Minor = -1,  ///< 转回分代 minor
  CWUFIN = 10       ///< 调了一个终结器（lgc.c CWUFIN）
};

// 收集器种类（lgc.c KGC_*）
enum class Kind : std::uint8_t { Inc, GenMinor, GenMajor };

// 分代年龄（lgc.h G_*，marked 低 3 位）
enum Age : std::uint8_t {
  G_NEW = 0,     // 本周期创建
  G_SURVIVAL = 1,  // 上一周期创建
  G_OLD0 = 2,    // 本周期被前向屏障判老（仍可指年轻对象）
  G_OLD1 = 3,    // 第一个完整老周期
  G_OLD = 4,     // 真老（不再访问）
  G_TOUCHED1 = 5,  // 本周期被后向屏障触碰
  G_TOUCHED2 = 6,  // 上一周期触碰
};

// 分配器：nsize==0 表示释放；失败返回 nullptr（可注入失败，M1 退出标准）
using ReallocFn =
    std::function<void*(void* ptr, std::size_t osize, std::size_t nsize)>;

class Collector;

/// 紧急回收期间的"抬根"守卫（M5b-2b 缺口 ②/④ 的收口）。
///
/// 参考有条不成文的约定：**分配本身不触发 GC**，只有 `luaC_checkGC` 那几个
/// 安全点触发。所以像 `pushclosure`（lvm.c:840）那种"先把新闭包写进栈槽 ra、
/// 再去 `luaF_findupval` 分配上值、最后才 `checkGC(L, ra + 1)`"的序列在参考里
/// 是安全的——中间那次分配压根不会扫栈。
///
/// 但**紧急回收不受这条约定保护**：它就在分配失败的那一刻跑。此刻新对象可能
/// 还躺在 `top` **之上**的槽里（OP_CLOSURE 的 ra 正是这种槽），于是被当成垃圾
/// 收掉，回头 `ncl->upvals[i] = ...` 就是 use-after-free。`--max-mem` 压得出：
/// "闭包带 upvalue + 协程 + yield" 的程序在紧帽下 asan 直接指到 pushclosure。
///
/// 解法沿用参考 ldo.c:455 的判据：**推进 GC 之前把 top 抬到本帧帧顶**
/// （protect entire activation register），回收结束再还原。钩子只在**当前帧是
/// Lua 帧**时生效：C 帧的 `CallInfo::top` 没人赋值（precalls 只给 Lua 帧算），
/// 抬它等于把 top 归零，反而制造悬垂。C 函数里"半成品只活在 C++ 局部"那一格
/// 归**锚点**管（见 Collector::anchor_obj），不归这里——两套机制的分界就画在
/// "有没有一个 Lua 帧顶可抬"。
class Emergency_roots {
 public:
  explicit Emergency_roots(Collector& c);
  Emergency_roots(const Emergency_roots&) = delete;
  Emergency_roots& operator=(const Emergency_roots&) = delete;
  ~Emergency_roots();

 private:
  Collector* c_;
  int saved_;
};

class Collector {
 public:
  /// seed = G->seed（lua_newstate 第三参，lstate.c:359）：hash 起点，经
  /// 桶位→pairs 顺序**可观测**，且带洞表 #t 的 hash_search 也拿它当随机源。
  /// 对拍要求双方同值：参考侧**必须**用 tools/reftable/refrun.c 跑（官方 CLI 走
  /// luaL_newstate → luai_makeseed，每进程随机，那两个面就是空的）。
  /// 默认值与 refrun 的默认 LUA_SEED 一致，改这里要一起改。
  explicit Collector(RootTable& roots, std::uint32_t seed = 0x55aa1234u)
      : roots_(roots), seed_(seed) {
    set_nil(&registry_);
  }
  ~Collector() { free_all(); }
  Collector(const Collector&) = delete;

  // 默认 malloc 分配器；测试可替换以注入失败
  void set_allocator(ReallocFn f) { realloc_fn_ = std::move(f); }

  // ---------- 分配（lmem.c luaM_realloc_ + lgc.c luaC_newobj） ----------
  void* reallocate(void* ptr, std::size_t osize, std::size_t nsize) {
    // **堆上限就在这一层判**（`set_mem_limit` 的注释讲为什么做成"假装分配
    // 失败"而不是新开一条报错通路）。判据是**增量**：只拦增长，释放与等长
    // 重分配永远放行——否则超限之后连"把内存还回去"都做不到，OOM 会变成
    // 不可恢复的死结。
    auto try_alloc = [&]() -> void* {
      if (nsize > osize && limit_ != 0) {
        const std::int64_t after =
            total_bytes() + static_cast<std::int64_t>(nsize - osize);
        if (after > static_cast<std::int64_t>(limit_)) return nullptr;
      }
      return realloc_fn_ ? realloc_fn_(ptr, osize, nsize)
                         : default_realloc(ptr, osize, nsize);
    };
    void* np = try_alloc();
    if (nsize > 0 && np == nullptr) {
      // lmem.c 失败路径：紧急全量 GC（跳过终结器）后重试一次
      if (!emergency_) {
        // **紧急回收是一个不受"安全点"约定保护的 GC**，见 Emergency_roots。
        Emergency_roots guard{*this};
        full_gc(/*emergency=*/true);
        // 重试**也要过帽的判**：回收之后可能就不超了，那正是这条路存在的
        // 理由（帽紧但活着）。直接调 do_alloc 会绕过上限，于是"超限"只在
        // 第一次生效——帽从此形同虚设，而且没有任何输出能看出来。
        np = try_alloc();
        if (np != nullptr) ++retry_count_;
      }
      if (np == nullptr) raise_oom();  // 宪法 4：抛 Raise
    }
    debt_ -= static_cast<std::int64_t>(nsize) -
             static_cast<std::int64_t>(osize);  // lmem.c:187
    return np;
  }

  /// luaC_newobj（lgc.c:291）拆成两步：C++ 里"先 placement new 再写头"是必须
  /// 的顺序——构造器会覆盖 tt/marked，而基类的 next 是无初值成员。分配裸内存，
  /// 构造完**必须** link_object 入 allgc，否则 free_all 漏掉它（泄漏）。
  void* alloc_object(std::size_t size) { return reallocate(nullptr, 0, size); }
  void link_object(GCObject* o, std::uint8_t type_tag) {
    o->next = allgc_;
    o->tt = type_tag;
    o->marked = white();  // luaC_newobj:297 新对象着当前白
    allgc_ = o;
  }

  GCObject* new_object(std::uint8_t type_tag, std::size_t size) {
    auto* o = static_cast<GCObject*>(alloc_object(size));
    link_object(o, type_tag);
    return o;
  }

  // ---------- 外部可回收类型（M5b-2a） ----------
  /// Closure/UpVal/Coroutine/RProto 定义在 lua.state，而依赖方向是
  /// core←obj←gc←state（PLAN §3），gc 不能 import 它们。参考在 lgc.c 里按
  /// tt 分发（getgclist:163 / reallymarkobject:339 / freeobj:836）；本处等价物
  /// 是装配期注入的函数指针组——**结构性决策仍留在 gc**（哪些 tt 是灰的、
  /// 线程要重回灰名单、开态上值不定黑，都只依赖 core 里的 tt 常量），钩子
  /// 只负责"读我不认识的 struct 的字段"。用裸函数指针而非 std::function：
  /// 实现都是无捕获函数，且这些都在分配/标记热路径上。
  struct Ext {
    std::int64_t (*size)(const GCObject*) = nullptr;  ///< objsize（lgc.c:113）
    GCObject** (*gclist)(GCObject*) = nullptr;        ///< getgclist
    /// 标记该对象的全部直接引用，返回"扫描的槽数"（propagatemark 的返回值，
    /// 增量步长按它计费）。开态上值走这里标一次值，之后恒灰不再遍历。
    std::int64_t (*traverse)(Collector&, GCObject*) = nullptr;
    bool (*upval_open)(const GCObject*) = nullptr;    ///< upisopen
    /// remarkupvals（lgc.c:406）：**死线程**的开态上值。GC 认不得 Thread 的
    /// 字段，由 state 提供：对每个开态上值 `c.mark(uv)`（VUPVAL 的 traverse
    /// 会把它的槽值一起标掉）。没有它，`x`（协程栈槽）被闭包捕获后，闭包
    /// 一旦变老不再被遍历，槽里的值就会在 minor 里被当作垃圾收掉
    /// （gengc.lua:83-105）。
    void (*mark_upvals)(Collector&, GCObject*) = nullptr;
    /// 析构 + 释放对象自持的子块；对象本体也由它 reallocate(…, 0) 释放
    void (*destroy)(Collector&, GCObject*) = nullptr;
  };
  void set_ext(Ext h) { ext_ = h; }
  /// 根枚举钩子：被调方对每个根调 mark_object/mark_value（参考
  /// restartcollection:440 直接写死 mainthread/l_registry/markmt——本侧的
  /// 线程栈与元表在 lua.state，只能注入）。
  void set_roots_fn(void (*fn)(Collector&)) { roots_fn_ = fn; }

  /// 本收集器所属 VM 的**显式上下文**（`void*` 是为了不引入 gc←state 依赖）。
  /// 所有"从 Collector 回调找回 VM"的钩子都读它，而不是线程局单例——
  /// 同一个 OS 线程里可以同时存在多台 VM。
  void set_ctx(void* c) { ctx_ = c; }
  void* ctx() const { return ctx_; }

  /// 紧急回收的抬根钩子（见 Emergency_roots）。装配期由 lua.state 注入：
  /// `enter` 返回要还原的 top（负数 = 没抬，leave 什么都不做）。
  void set_emergency_guard(int (*enter)(Collector&),
                           void (*leave)(Collector&, int)) {
    emergency_enter_ = enter;
    emergency_leave_ = leave;
  }

  /// 外部遍历钩子的标记入口（lgc.c markvalue/markobject 的公开面）
  void mark(GCObject* o) { mark_object(o); }
  /// remarkupvals 的判据要问"这个上值本轮访问过没有"（参考 `!iswhite(uv)`）
  bool white_of(const GCObject* o) const { return iswhite(o); }
  void mark(const Value* v) { mark_value(v); }
  /// 原子阶段？（traversethread 靠它区分"最终遍历"）
  bool in_atomic() const { return state_ == State::Atomic; }

  obj::Table* new_table(std::uint32_t asize = 0, std::uint32_t nsize = 0) {
    // 构造对 GC 原子化：先分配全部子块（可失败，失败自清），再分配表头
    // 入链——入链后不再有任何可失败操作。若在"入链后再分配子块"的窗口里
    // 触发紧急 GC，半成品会被收走而构造者仍持其指针写它（UAF，asan 实证）；
    // C 靠 luaH_new 入链后不分配、子块在锚定后 resize 来规避，此处等价达成。
    Value* a = nullptr;
    obj::Node* nd = nullptr;
    check_array_size(asize);                      // luaH_resize:720
    nsize = checked_hash_size(nsize);             // setnodevector 的闸门 + 取整
    try {
      if (asize) a = static_cast<Value*>(reallocate(nullptr, 0, asize * sizeof(Value)));
      if (nsize)
        nd = static_cast<obj::Node*>(
            reallocate(nullptr, 0, nsize * sizeof(obj::Node)));
    } catch (...) {
      if (a) reallocate(a, asize * sizeof(Value), 0);
      if (nd) reallocate(nd, nsize * sizeof(obj::Node), 0);
      throw;  // Raise 原样上抛（宪法 4）
    }
    auto* t = static_cast<obj::Table*>(
        new_object(tt::VTABLE, sizeof(obj::Table)));  // 此后无失败点
    t->metatable = nullptr;
    t->gclist = nullptr;
    for (std::uint32_t i = 0; i < asize; i++) set_nil(&a[i]);
    t->array = a;
    t->asize = asize;
    for (std::uint32_t i = 0; i < nsize; i++) {
      set_nil(&nd[i].key);
      set_empty(&nd[i].value);  // 空槽：value 为 empty
      nd[i].next = 0;
    }
    t->node = nd;
    t->nsize = nsize;
    t->lastfree = nd + nsize;  // setnodevector：全部位置空闲
    // **`asize / 2`，不是 0**：参考的 `luaH_new` 不碰 hint，但 `lua_createtable`
    // 与表构造器的预分配都走 `luaH_resize`，而它写 `*lenhint(t) = newasize / 2u`
    // （ltable.c:742）。本侧 new_table 是"new+resize 融合"，漏掉这一行会让
    // **带洞表的 `#t` 搜到另一个 border**（实测：`#{1,nil,nil,4,5,6,7,8}` 参考 8、
    // 漏时 1——hint=0 让搜索从键 0 起步，一步就撞上洞）。M1 起就存在，orderdiff
    // 的带洞表用例没覆盖"洞在上半区"这种形状所以一直没响。
    t->lenhint = asize / 2u;
    // 注意：**不**初始化弱表模式——本侧没有这个字段（理由见 obj::Table 的注释）
    // 注意：分配路径**不**触发 GC 步进——C 的 luaC_newobj 同样不触发。
    // luaC_condGC 只在对象已锚定（入栈/入表）的安全点调用（M5 VM 负责）。
    return t;
  }

  /// 弱表模式：**getmode（lgc.c:595）的逐字照抄**，每次现场读元表的 `__mode`。
  ///
  /// 三条容易抄丢的东西，都在参考那 11 行里：
  ///   1. **元表没有 `__mode`、或它不是串 ⇒ 强表**（`!ttisstring(mode)` 那一支；
  ///      `__mode = 3` 不报错也不变弱）；
  ///   2. 位序是 `(weakkey != NULL) << 1 | (weakvalue != NULL)` ⇒ **bit0 弱值、
  ///      bit1 弱键**，写反了 `'k'` 会变成 `'v'`（变异 weak-mode-bits-swapped）；
  ///   3. 判据用 `strchr` ⇒ **遇到 NUL 就停**：`__mode = "k\0v"` 只弱键。
  /// 为什么**不**缓存成字段：参考每轮重读，所以
  ///   local mt = {__mode = "kv"}; local t = setmetatable({}, mt)
  ///   mt.__mode = "strong"
  /// 在参考里下一轮 GC 就不弱了——这是可观察面（vm_tests V127c 钉住）。
  /// 第八批建它之前差点存成字段，是 lgc.c 那行 `gfasttm` 救的。
  int mode_of(obj::Table* t) {
    if (t->metatable == nullptr || mode_name_ == nullptr) return 0;
    Value k;
    set_gc(&k, reinterpret_cast<GCObject*>(mode_name_));
    const Value* v = t_get(t->metatable, k);
    if (v == nullptr || !is_string(v)) return 0;
    int m = 0;
    for (const char c : obj::gco2ts(gc_value(v))->view()) {
      if (c == '\0') break;  // strchr 的语义
      if (c == 'v') m |= 1;
      else if (c == 'k') m |= 2;
    }
    return m;
  }

  // 测试用：把 key→value 放进哈希槽 i（真实插入是 ltable/M2；GC 只线性遍历）
  void test_put(obj::Table* t, std::uint32_t i, const Value& k,
                const Value& v) {
    assert(i < t->nsize);
    t->node[i].key = k;
    t->node[i].value = v;
    // 写屏障：黑表写入白键/值（后向，照 lvm.c:348）
    barrier_back(obj2gco(t), &t->node[i].key);
    barrier_back(obj2gco(t), &t->node[i].value);
  }
  bool slot_empty(const obj::Table* t, std::uint32_t i) const {
    return t->node[i].value_empty();
  }
  bool key_dead(const obj::Table* t, std::uint32_t i) const {
    return t->node[i].key_is_dead();
  }

  /// luaS_newlstr（lstring.c:248）：≤LUAI_MAXSHORTLEN 走 internshrstr
  /// （桶链查找 + 死串复活），否则建正则长串（数据头后内联，一次分配）。
  obj::TString* new_string(std::string_view s) {
    if (s.size() <= MAXSHORTLEN) return internshrstr(s.data(), s.size());
    auto* ts = createlngstrobj(s.size());
    std::memcpy(ts->data(), s.data(), s.size());
    return ts;  // 同上：不在分配路径触发 GC
  }

  /// luaS_hash（lstring.c:53）逐位照抄——**可观测规格，禁换**（ADR-0009：
  /// hash→桶位→luaH_next 物理序 = pairs 顺序）。可对拍的是**串键**顺序；
  /// 整数键顺序跨方言不可比（hashpow2 是 k&(size-1)，平移键集会改碰撞；
  /// 且 0-based 让数组部分边界本身移动）——见 ADR-0009 判据修正与
  /// tools/reftable/orderdiff.py 头部。回归网：orderdiff（含换种子负对照）。
  /// uint32 回绕算术与 C 的 unsigned int 一致。
  static std::uint32_t hash_shr(const char* str, std::size_t l,
                                std::uint32_t seed) {
    std::uint32_t h = seed ^ static_cast<std::uint32_t>(l);
    for (std::size_t i = l; i > 0; i--)
      h ^= ((h << 5) + (h >> 2) +
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(str[i - 1])));
    return h;
  }

  /// luaS_hashlongstr（lstring.c:61）：长串惰性全量哈希一次（5.5.1 无采样，
  /// "采样"是 5.1 旧事）。起点 hash=seed（createstrobj 置入）。
  std::uint32_t hash_long(obj::TString* ts) {
    if (ts->extra == 0) {  // 未算过
      ts->hash = hash_shr(ts->contents, ts->u.lnglen, ts->hash);
      ts->extra = 1;  // "has hash"
    }
    return ts->hash;
  }

  std::uint32_t seed() const { return seed_; }
  std::size_t strt_size() const { return strt_.size(); }
  std::size_t strt_nuse() const { return strt_nuse_; }

  // ---------- 写屏障（lgc.c luaC_barrier_ / luaC_barrierback_） ----------
  // 前向：黑 o 指向白 v → 立即标记 v（恢复不变式）
  void barrier(GCObject* o, const Value* v) {
    if (v->is_collectable() && isblack(o) && iswhite(gc_value(v)))
      barrier_forward(o, gc_value(v));
  }
  // 后向：黑 o 指向白 v → o 退回灰（table 频繁变更时用）
  void barrier_back(GCObject* o, const Value* v) {
    if (v->is_collectable() && isblack(o) && iswhite(gc_value(v)))
      barrier_back_(o);
  }
  /// luaF_closeupval 的 GC 半边（lfunc.c:205-208）：
  /// `if (!iswhite(uv)) { nw2black(uv); luaC_barrier(uv, slot); }`
  ///
  /// **闭态上值不能是灰色**。开态上值在 reallymarkobject 里被涂灰
  /// （lgc.c:349；它们不进灰名单，靠所属线程反复重扫）。如果这枚上值是在
  /// **线程死亡 / 帧退出**的时候才被关闭的，那枚灰就永久留下了：下一轮
  /// `markold` 只重扫 OLD1 里的**黑**对象（灰的假定"已在灰名单上"，而闭态
  /// 上值永远不在任何名单里），于是它的值再也没人标。
  /// 实测（gengc.lua:83-105，asan 确认 heap-use-after-free）：老闭包 f 持有
  /// x，协程被回收时 x 在 sweep 里被关闭（灰），下一轮 `{123}` 被当垃圾收掉，
  /// `f()` 读已释放的表。
  void close_upval(GCObject* uv, const Value& v) {
    if (iswhite(uv)) return;  // 白/死上值不碰（参考同判据）
    nw2black(uv);             // 闭态上值涂黑
    if (v.is_collectable())
      barrier_gc(uv, gc_value(&v));  // 白值重标（luaC_barrier）
  }
  /// 前向屏障的 GCObject* 形态：元表这种"字段不是 Value"的引用没有
  /// is_collectable 可问，直接按对象判色。
  void barrier_gc(GCObject* o, GCObject* v) {
    if (isblack(o) && iswhite(v)) barrier_forward(o, v);
  }
  /// 设元表 + 跟上写屏障（lapi.c lua_setmetatable 的 luaC_barrier(L, obj, h)）。
  /// 谁裸写 t->metatable 谁就是在赌"本轮没人把 t 涂黑"——压力模式下必输。
  /// 末尾那一手是 **luaC_checkfinalizer**（参考就在 lua_setmetatable 里做）：
  /// 新元表带 `__gc` 就把表迁进 finobj。判 `__gc` 要认得元方法名，gc 不认，
  /// 所以走钩子；钩子没装（Collector 独立用）就等于没有终结器。
  void set_metatable(obj::Table* t, obj::Table* mt) {
    t->metatable = mt;
    if (mt != nullptr) {
      barrier_gc(obj2gco(t), obj2gco(mt));
      if (checkfinalizer_fn_ != nullptr)
        checkfinalizer_fn_(*this, obj2gco(t), mt);
    }
  }
  /// Udata 版（lapi.c:985-992 的 `case LUA_TUSERDATA`）：与表**同一条协议**——
  /// 写字段、上前向屏障、再 checkfinalizer。参考把三段写在同一个 switch 的两个
  /// 分支里，本侧照抄成两个重载；**少任何一段都是漏**：少屏障 ⇒ 黑 Udata 收白元表
  /// （`__gc` 随元表一起消失），少 checkfinalizer ⇒ 句柄的 `__gc` 永远不跑（文件
  /// 描述符泄漏，而 asan 看不见，因为 FILE* 指向的内存还活着）。
  void set_metatable(obj::Udata* u, obj::Table* mt) {
    u->metatable = mt;
    if (mt != nullptr) {
      barrier_gc(obj2gco(u), obj2gco(mt));
      if (checkfinalizer_fn_ != nullptr)
        checkfinalizer_fn_(*this, obj2gco(u), mt);
    }
  }

  // ---------- Udata（luaS_newudata，lstring.c:286） ----------
  /// 分配一个带 `nuvalue` 个 uservalue、payload 长 `len` 字节的全 userdata。
  /// 参考的 `s > MAX_SIZE - udatamemoffset(nuv)` 上界检查在这里**不需要**：
  /// 那条防的是 `sizeudata` 无符号回绕，而本侧分配失败走 `reallocate` 的
  /// Raise 路径（宪法 4），回绕不了也 OOM 得下去。
  obj::Udata* new_udata(std::size_t len, std::uint16_t nuvalue) {
    auto* u = static_cast<obj::Udata*>(
        new_object(tt::VUSERDATA, obj::sizeudata(nuvalue, len)));
    // 裸分配不走成员初始化器（同 new_table 的注释）：每个字段都要显式写。
    u->nuvalue = nuvalue;
    u->len = len;
    u->metatable = nullptr;
    u->gclist = nullptr;
    for (std::uint16_t i = 0; i < nuvalue; i++) set_nil(&u->uv[i].uv);
    return u;
  }
  /// lua_getiuservalue：n 越界交回"没有"（参考交回 -1 让调用方推 nil）。
  /// **n 是 0-based**（DIALECT §3 的索引族，与 getupvalue/getlocal 同规）。
  const Value* get_uservalue(obj::Udata* u, std::uint32_t n) const {
    if (n >= u->nuvalue) return nullptr;
    return &u->uv[n].uv;
  }
  /// lua_setiuservalue（lapi.c:1004-1021）：写槽 + **后向屏障**。
  /// 参考那句 `luaC_barrierback(L, gcvalue(o), s2v(L->top.p - 1))` 是承重的：
  /// Udata 已经黑了（比如它挂在一张已标黑的表里）而新值是白对象，不重访就漏标。
  /// 与 `t_set` 的哈希值屏障同族，所以判据也同族（负对照 uservalue-barrier）。
  bool set_uservalue(obj::Udata* u, std::uint32_t n, const Value& v) {
    if (n >= u->nuvalue) return false;
    u->uv[n].uv = v;  // Value 是平凡可复制的（tt 一起搬，righttt 不变式跟着走）
    barrier_back(obj2gco(u), &u->uv[n].uv);
    return true;
  }

  // 数组槽写入（0-based）+ 前向屏障
  void set_array(obj::Table* t, std::uint32_t i, const Value& v) {
    assert(i < t->asize);
    t->array[i] = v;
    barrier(obj2gco(t), &t->array[i]);
  }

  // ---------- UTable 公共操作（0-based；driver/VM 用） ----------
  /// luaH_resize 公共入口（VM 的 SETLIST/NEWTABLE 用）
  void table_resize(obj::Table* t, std::uint32_t newasize,
                    std::uint32_t nhsize) {
    resize(t, newasize, nhsize);
  }
  /// lerr 接线：VM 装配错误消息回调（raise_error 经此构造错误值）
  /// 外部类型 id → 短名（装配期注入，见下面的同名私有成员）
  void set_extern_name_fn(std::function<std::string(std::uint32_t)> f) {
    extern_name_fn = std::move(f);
  }
  void set_error_fn(std::function<void(Collector&, const char*)> f) {
    error_fn = std::move(f);
  }
  /// luaH_set 本质路径：数组命中直写 / 哈希命中改值 / 新键 newkey。
  /// 屏障用后向（C 对 table 的一贯选择：黑表退灰重访，键值一并覆盖）。
  void t_set(obj::Table* t, const Value& key0, const Value& v) {
    Value key = normkey(key0, /*forset=*/true);
    if (key.tt == tt::VNIL) raise_error("table index is nil");  // nil 键
    if (key.tt == tt::VEXTERN_BORROW) {
      // 借用句柄**不能当表键**（ADR-0015 决策 2 修订）：键要活得比表达式久，
      // 而借用的定义就是活不过本次宿主调用。按地址做键还会在对象释放、地址
      // 被复用后指到错的条目——那是比"报错"贵得多的错。
      const std::string n =
          extern_name_fn != nullptr ? extern_name_fn(key.type_id) : "external";
      raise_error(("table index is a borrowed '" + n + "' value").c_str());
    }
    if (key.tt == tt::VEXTERN_AGG || key.tt == tt::VEXTERN_BOX ||
        key.tt == tt::VEXTERN_OWNED || key.tt == tt::VEXTERN_SHARED) {
      // 聚合体/boxed 值不能当表键（ADR-0015 决策 2）：按值哈希要求它与 `==`
      // 完全一致（含浮点 NaN 那类边角），按身份又会出现"a == b 但占两个键"。
      // 名字要问 VM 的注册表——gc 在 state 之下，拿不到，所以走装配期注入。
      const std::string n =
          extern_name_fn != nullptr ? extern_name_fn(key.type_id) : "external";
      raise_error(("table index is a '" + n + "' value").c_str());
    }
    if (key.tt == tt::VNUMINT) {
      const auto k = key.payload.i;
      if (k >= 0 && static_cast<std::uint64_t>(k) < t->asize) {
        Value& slot = t->array[k];
        if (is_nil(&v))
          set_nil(&slot);  // 数组删除：nil 即空（参考为 tag 置空）
        else {
          slot = v;
          barrier_back(obj2gco(t), &slot);
        }
        return;
      }
    }
    if (const Value* old = getgeneric(t, key, false)) {  // 键已存在
      Value* slot = const_cast<Value*>(old);
      if (is_nil(&v))
        set_empty(slot);  // 删除：value 置空、键留槽（deleted 节点）
      else {
        *slot = v;
        barrier_back(obj2gco(t), slot);
      }
      return;
    }
    if (is_nil(&v)) return;  // 给不存在键写 nil：no-op（luaH_newkey 跳过）
    newkey(t, key, &v);
    barrier_back(obj2gco(t), &v);  // 值屏障（C 在 OP_SETTABLE 层做）
  }
  /// luaH_pset（finishset 链内用）：键已存在则写并返回 true；**缺席**返回 false
  /// （调用方走 __newindex 链或下一环）。
  ///
  /// "缺席"看的是**槽位内容**，不是键的位置——这条抄漏过一次：
  ///   * 数组部分：`luaH_fastseti`（ltable.h:61）只在
  ///     `checknoTM(mt, TM_NEWINDEX) || !tagisempty(tag)` 时才直接写，即
  ///     **空槽 + 有 __newindex ⇒ 走元方法**。本侧此前"数组范围内恒存在"，于是
  ///     "把元素置 nil 再写回来"绕过了 __newindex（tablediff 用例 45 抓到）。
  ///   * 哈希部分：`finishnodeset` 判的是 `!ttisnil(slot)`，而
  ///     `LUA_VEMPTY = makevariant(LUA_TNIL, 1)` 是 nil 的变体 ⇒ **已删除的键算
  ///     缺席**，同样走元方法。
  /// 没有 __newindex 时两条路殊途同归（finishset 的 `tm == nullptr` 分支直接
  /// t_set 写进去），所以这个改动只影响"带 __newindex 的表"。
  bool t_set_existing(obj::Table* t, const Value& key0, const Value& v) {
    Value key = normkey(key0, /*forset=*/true);
    if (key.tt == tt::VNUMINT) {
      const auto k = key.payload.i;
      if (k >= 0 && static_cast<std::uint64_t>(k) < t->asize) {
        Value& slot = t->array[k];
        if (is_empty(&slot)) return false;  // 空槽 = 缺席（tagisempty）
        if (is_nil(&v))
          set_nil(&slot);
        else
          slot = v;
        barrier_back(obj2gco(t), &slot);
        return true;
      }
    }
    // 已删除的节点（键在、值空）同样是缺席：getgeneric 只看键，这里补内容判据
    if (const Value* old = getgeneric(t, key, false);
        old != nullptr && !is_empty(old)) {
      Value* slot = const_cast<Value*>(old);
      if (is_nil(&v))
        set_empty(slot);
      else
        *slot = v;
      barrier_back(obj2gco(t), slot);
      return true;
    }
    return false;
  }
  /// luaH_get：nullptr = 缺席（nil 与"无"在语义上同为缺席）
  const Value* t_get(obj::Table* t, const Value& key0) {
    Value key = normkey(key0, /*forset=*/false);
    if (key.tt == tt::VNIL) return nullptr;
    if (key.tt == tt::VNUMINT) {
      const auto k = key.payload.i;
      if (k >= 0 && static_cast<std::uint64_t>(k) < t->asize) {
        const Value& s = t->array[k];
        return is_empty(&s) ? nullptr : &s;  // tagisempty，见上方注释
      }
    }
    const Value* v = getgeneric(t, key, false);
    return (v == nullptr || is_empty(v)) ? nullptr : v;
  }
  /// luaH_Hgetshortstr 的对应物：**短串键**的专用查找。短串是 intern 的，
  /// 所以节点键与查询键可以按**指针**比（参考 eqshrstr 同规）。热 GETFIELD
  /// 的键几乎都是短串常量，走这里能省掉 t_get → getgeneric → mainposition
  /// → equalkey 的四层调用。
  ///
  /// 前提：`key` 必须是短串（调用方先查 `key.tt == tt::VSHRSTR`）。
  /// 返回 nullptr = 缺席（含已删除/空值节点）。
  [[gnu::always_inline]] const Value* t_getstr(obj::Table* t,
                                               obj::TString* key) {
    if (t->nsize == 0) return nullptr;
    obj::Node* n = t->node + (key->hash & (t->nsize - 1u));
    for (;;) {
      if (tt::novariant(n->key.tt) == tt::VSHRSTR &&
          obj::gco2ts(gc_value(&n->key)) == key)
        return is_empty(&n->value) ? nullptr : &n->value;
      const int nx = n->next;
      if (nx == 0) return nullptr;
      n += nx;
    }
  }

  /// luaH_next（ltable.c:361）：数组下序 → 哈希物理序；返回 false 终止
  bool t_next(obj::Table* t, const Value& key0, Value& nk, Value& nv) {
    std::uint32_t i = findindex(t, key0);
    for (; i < t->asize; i++)
      if (!is_empty(&t->array[i])) {  // tagisempty（ltable.c:361）
        set_int(&nk, static_cast<std::int64_t>(i));  // Dialect: pos-site
        nv = t->array[i];                            // （luaH_next +1 移除）
        return true;
      }
    for (i -= t->asize; i < t->nsize; i++) {
      obj::Node* n = &t->node[i];
      if (!is_empty(&n->value)) {
        nk = n->key;
        nv = n->value;
        return true;
      }
    }
    return false;
  }
  /// luaH_getn（ltable.c:1301）：border = 元素个数（方言下与 1-based 数值同）
  std::uint64_t t_len(obj::Table* t) {
    const std::uint32_t asize = t->asize;
    if (asize > 0) {
      const std::uint32_t maxvicinity = 4;
      std::uint32_t limit = t->lenhint != 0 ? t->lenhint : 1u;
      auto arr_empty = [&](std::uint32_t n) { return is_empty(&t->array[n - 1]); };
      if (arr_empty(limit)) {  // t[limit] 空：border 在前
        for (std::uint32_t i = 0; i < maxvicinity && limit > 1; i++) {
          limit--;
          if (!arr_empty(limit)) {
            t->lenhint = limit;
            return limit;
          }
        }
        t->lenhint = binsearch(t, 0, limit);  // [0, limit) 二分
        return t->lenhint;
      }
      for (std::uint32_t i = 0; i < maxvicinity && limit < asize; i++) {
        limit++;
        if (arr_empty(limit)) {  // t[limit] 空：limit-1 是 border
          t->lenhint = limit - 1;
          return limit - 1;
        }
      }
      if (arr_empty(asize)) {
        t->lenhint = binsearch(t, limit, asize);  // [limit, asize) 二分
        return t->lenhint;
      }
      t->lenhint = asize;  // 数组满：border 在哈希部分或即 asize
    }
    if (t->nsize == 0 || hash_key_absent(t, asize)) return asize;
    return hash_search(t, asize);  // 键 asize 在场 → border 在哈希部分
  }

  // ---------- 根 ----------
  Value& registry() { return registry_; }
  std::vector<Value>& main_stack() { return main_stack_; }
  void add_root(GCObject* o) { extra_roots_.push_back(o); }
  void clear_extra_roots() { extra_roots_.clear(); }

  // ---------- 加载期锚点（M5b-2b 缺口 ②） ----------
  /// 参考的机制（`luaD_anchorobj`，ldo.c:1164）：把 obj 临时压栈 →
  /// `luaH_set(anchor, obj, obj)` → 弹。**锚点表就是"对象映到自己"**，表本身
  /// 有根（`ls->h`，由 `luaD_protectedparser` 带进来），所以里面的东西死不了。
  /// 解锚没有专门函数，就是把那个键置 nil（lparser.c:847-848 对 `fs->kcache`
  /// 就这么干）。参考注释还点明：**新键插入时 `luaH_set` 已经上了屏障，这里
  /// 不用再上一次**——本侧走 `t_set`，同样自带 `barrier_back`。
  ///
  /// 与参考的一处结构差别（记录在案，不是偷懒）：参考**每次加载新建一张**锚点
  /// 表、加载完随 SParser 整块丢掉；本侧做成常驻的一张（与 registry 同级有根）
  /// + 逐对象解锚。理由是"加载期再分配一张表"本身就是个可失败点，而它要保护的
  /// 恰恰是"分配失败时的紧急回收"——自己给自己下套。
  ///
  /// **解锚能真的放掉对象，靠的是 `visit_table_entries` 对空槽做 `clear_key`**
  /// （照抄参考 `traversestrongtable`）。那条不成立时锚点表就是一张"只进不出"
  /// 的表——见 gc_tests T32e 的负对照。
  void anchor_obj(GCObject* o) {
    Value v;
    set_gc(&v, o);
    // **临时锚**：照抄 `luaD_anchorobj` 的第一行——参考的原话是 "First, anchor
    // the object temporarily in the stack, **as luaH_set may call an emergency
    // GC**"。`t_set` 插新键时可能 rehash → 再分配 → 紧急回收，而那一刻对象
    // 还没进锚点表，于是"上锚"这一步自己就能把要锚的对象收掉（asan 实测：
    // load_proto 里 `rp->src = &p` 写已释放内存）。本侧加载期没有现成的
    // Lua 栈窗口可用，改扫一条同等的临时根数组（见 mark_roots）。
    temp_anchor_.push_back(o);
    try {
      t_set(anchor_table(), v, v);  // 键 = 值 = 对象自己
    } catch (...) {
      temp_anchor_.pop_back();  // Raise 上抛也要退栈，否则对象永生
      throw;
    }
    temp_anchor_.pop_back();
  }
  void unanchor_obj(GCObject* o) {
    if (is_nil(&anchor_)) return;  // 表还没建过 → 里面必然没有它
    Value k;
    set_gc(&k, o);
    Value nil{};
    t_set(obj::gco2t(gc_value(&anchor_)), k, nil);
  }
  /// 锚点表里的条目数（单测钉"解锚真的出了账"用）。
  std::size_t anchor_count() const {
    if (is_nil(&anchor_)) return 0;
    const obj::Table* t = obj::gco2t(gc_value(&anchor_));
    std::size_t n = 0;
    for (std::uint32_t i = 0; i < t->nsize; i++)
      if (!is_empty(&t->node[i].value)) n++;
    return n;
  }

  /// 加载期安全点。参考的加载期只有两处 `luaC_checkGC`：llex.c:146（intern 出
  /// 新短串之后）与 lparser.c:850（`close_func` 末尾 shrink 完 vector 之后）。
  /// 本侧同位——**加载期的分配点全在 lua.load**（词法/语法/codegen 三段是纯
  /// 编译器侧结构，串是 std::string，不碰 Collector），所以这两处就够。
  ///
  /// `--load-gc-stress` 下每次做**完整一轮**收集，而不是推进一步。理由不是
  /// 图快，是**可判定**：负对照要的是"摘掉任一处 anchor 必须炸"，而一步能走
  /// 多远取决于 `work2do` 与当时有多少活对象——同一个变异，程序大一点小一点
  /// 就时响时不响（实测：摘掉主闭包那条锚，一步式在 mc1 上响、在修好步进
  /// 机之后不响）。整轮收集把"没挂上根"直接变成"已经释放"，探针才有确定性。
  /// 代价是 O(allgc) × 安全点数，这是测试模式，接受。
  void load_safety_point() {
    if (load_stress_) {
      if (!stopped_) full_gc();
      return;
    }
    check_gc();
  }
  /// **只在 `--load-gc-stress` 下**推进的探测点。用途很窄但明确：装配期
  /// （ltm::init / 各库 open）在参考里靠"表一建好就压在 Lua 栈上"保命，本侧
  /// 建表返回裸指针，靠锚点表保命——参考那几个位置没有 `luaC_checkGC`，
  /// 所以这里也不该在正常模式下凭空加一个（那会改变启动期的 GC 节奏）。
  /// 但**锚点必须被证明承重**，否则就是白写的装饰；这个点就是专门给负对照
  /// 用的机关：平时恒空转，开 `--load-gc-stress` 才扫。
  void stress_only_point() {
    if (load_stress_ && !stopped_) full_gc();
  }
  void set_load_stress(bool on) { load_stress_ = on; }
  bool load_stress() const { return load_stress_; }

  // ---------- GC 驱动（lgc.c 状态机忠实移植） ----------
  /// luaC_condGC（lvm.c:1184 的 checkGC 宏）。**只能在安全点调用**：刚 new
  /// 出来、还没挂到任何根上的对象在这里被扫到就变悬垂——参考正是靠"分配本身
  /// 不触发 GC、只有安全点触发"来保证这一点，所以压力模式也挂在安全点上，
  /// 而不是挂在分配上（挂在分配上会自己制造悬垂，测出来的全是假 bug）。
  void check_gc() {
    if (stopped_) return;
    if (debt_ <= 0) step();
  }
  /// 自检开关（vmdriver `--inv-check[=N]`，N = 每 N 个安全点查一遍，摊薄
  /// O(allgc) 的开销）。
  bool inv_check_on() const { return inv_check_ && !stopped_; }
  /// 不变式自检的入口。**只许由 VM 在"top 已抬到 ci->top"的块里调用**：
  /// check_invariant 走 traverse_thread，而它在原子阶段会把 top 以上的死切片
  /// 清成 nil——top 没抬就等于清掉活局部（M5b-2a 同一个坑，见 lua.vm.cppm
  /// 循环头引的 ldo.c:455）。这也是它不挂在 check_gc/分配点上的原因：那三个
  /// 分配安全点在纯算术/纯建表的程序里一次都不走，自检会静默空转
  /// （实测：负对照摘掉 set_metatable 的屏障，挂在 check_gc 上的自检完全不响）。
  void inv_check() {
    if (!inv_check_) return;
    if ((++inv_tick_ % inv_check_stride_) != 0) return;
    if (check_invariant() != 0) inv_abort();
  }
  /// 打开三色不变式自检（vmdriver `--inv-check`）。stride 是"每多少次安全点查
  /// 一遍"：自检是 O(allgc)，语料全量跑时按步长摊薄。
  void set_inv_check(bool on, unsigned stride = 1) {
    inv_check_ = on;
    inv_check_stride_ = stride == 0 ? 1 : stride;
    refresh_urgent_();
  }
  bool stress() const { return stress_; }
  void stop(bool s = true) { stopped_ = s; refresh_urgent_(); }
  bool stopped() const { return stopped_; }

  // ---------- 循环头的"本轮要不要停下来看 GC"（债-P4 第二刀） ----------
  /// `execute` 的循环头**每条字节码**都要问一次这件事。原来问的是
  /// `(stress() || inv_check_on()) && !stopped()` —— 三次字段读 + 两次短路
  /// 求值，消融实测值 **7 条机器指令/字节码**（占当时 63 条欠账的 11%）。
  ///
  /// 折成一个**派生位** `urgent_` 后只剩一次 load + 一次分支。派生位由
  /// 下面这几个写者维护，**没有别的写者**（2026-11-04 全量核过：运行期只有
  /// `collectgarbage("stop")`/`"restart"` 两处会改，其余是启动期与 `"step"`
  /// 的临时态）。
  ///
  /// **为什么不用"把三个字段折成位掩码"那种写法**：掩码只省一次 load，
  /// 仍要两次测试；派生位是"算一次、读很多次"，而读者是热路径、写者全是
  /// 冷路径。**代价是漏一个写者就静默失效**——`--gc-stress` 不推进、
  /// `--inv-check` 不自检，而这两种失效 `./test.sh full` 都拦不住（自检本来
  /// 就是 debug 档才开）。所以每个写者都配了一条负对照：摘掉它的
  /// `refresh_urgent_()` ⇒ 对应探针必红。
  bool urgent() const { return urgent_; }
  /// 重算派生位。**每个写者末尾必须调**（见 `urgent()` 的注释）。
  void refresh_urgent_() { urgent_ = (stress_ || inv_check_) && !stopped_; }
  /// **内部停步**（参考 GCSTPGC/GCSTPCLS：跑终结器时 GC 整个停掉）。
  /// 与"用户 stop"分开是**可观测**的：参考 `lua_gc` 只在内部停步时返回 -1，
  /// `luaB_collectgarbage` 的 checkvalres 于是让整条调用**不返回值** ⇒
  /// `collectgarbage()` 在 `__gc` 里是 nil；用户 `collectgarbage"stop"` 之后
  /// 调 `collectgarbage"count"` 仍然有值（gc.lua:698-705 钉的是前者）。
  void set_internal_stop(bool s) { internal_stop_ = s; }
  bool internal_stop() const { return internal_stop_; }
  void set_pause(int percent) { gcpause_ = percent; }
  State state() const { return state_; }
  Kind kind() const { return kind_; }
  void set_stress(bool on) { stress_ = on; refresh_urgent_(); }

  // ---------- collectgarbage（lapi.c lua_gc 的其余分支） ----------
  /// LUA_GCRESTART：luaE_setdebt(g,0) + 清 gcstp。
  /// **必须走 set_debt 而不是 `debt_ = 0`**：`totalbytes_ - debt_` 才是
  /// `collectgarbage("count")`，直接清零等于把"当前存活字节数"改写成初值
  /// （实测 gc.lua 的 steps 段之后 count 从 600KB 跳到 17GB，随后
  /// `until gcinfo() > 2*x` 的循环按这个假数把堆撑到 20GB）。
  void restart() {
    set_debt(0);
    stopped_ = false;
    refresh_urgent_();
  }
  /// LUA_GCISRUNNING：gcrunning(g) 是 "gcstp == 0"（lgc.h:216）——问的是
  /// "有没有被停掉"，不是"这一轮扫完了没"
  bool running() const { return !stopped_; }
  /// LUA_GCSTEP：先按 n 改债再条件推进一步；返回"这一步是否收尾了本轮"。
  /// n<=0 强制一步（参考把 debt 直接归零）。期间临时解除 stopped_：
  /// collectgarbage("step") 在 stop 之后仍要能手动推进。
  bool step_bytes(std::int64_t n) {
    bool old = stopped_;
    stopped_ = false;
    refresh_urgent_();  // 临时解除期间派生位跟着变（终结器会重入 VM）
    // 同上：改债要保 `totalbytes_ - debt_` 不变（参考 lua_gc 的 LUA_GCSTEP
    // 也是 luaE_setdebt）。
    set_debt((n <= 0) ? 0 : debt_ - n);
    bool work = false;
    if (debt_ <= 0) {
      step();
      work = true;
    }
    stopped_ = old;
    refresh_urgent_();
    return work && state_ == State::Pause;
  }

  // luaC_step：增量走 incstep，分代 minor 走 youngcollection
  void step() {
    if (stopped_) return;
    switch (kind_) {
      case Kind::Inc:
      case Kind::GenMajor:
        inc_step();
        break;
      case Kind::GenMinor:
        young_collection();
        set_minor_debt();
        break;
    }
  }

  // 状态机单步（lgc.c singlestep:1617）；fast=true 时清扫一步扫完
  int single_step(bool fast = false) {
    switch (state_) {
      case State::Pause:
        restart_collection();
        state_ = State::Propagate;
        return 1;
      case State::Propagate:
        if (gray_ == nullptr) {
          state_ = State::EnterAtomic;
          return 1;
        }
        return propagate_one();
      case State::EnterAtomic:
        atomic();
        if (checkmajorminor()) return Step2Minor;
        entersweep();
        return AtomicStep;
      case State::SweepAllgc:
        sweep_step(State::SweepFinobj, &finobj_, fast);
        return GCSWEEPMAX;
      case State::SweepFinobj:
        sweep_step(State::SweepTobefnz, &tobefnz_, fast);
        return GCSWEEPMAX;
      case State::SweepTobefnz:
        sweep_step(State::SweepEnd, nullptr, fast);
        return GCSWEEPMAX;
      case State::SweepEnd:
        check_sizes();  // checkSizes（lgc.c:935）：串表稀疏则减半
        state_ = State::CallFin;
        return GCSWEEPMAX;
      case State::CallFin:  // 每步调一个终结器
        if (tobefnz_ != nullptr && !emergency_) {
          finalize_one();
          return CWUFIN;
        }
        state_ = State::Pause;  // 终结器跑完，周期结束
        return Step2Pause;
    }
    return 1;
  }

  // luaC_runtilstate（fast 仅供测试/收尾，与 C 一致）
  void run_until(State target, bool fast = true,
                 [[maybe_unused]] int cap = 1000000) {
    while (state_ != target) {
      single_step(fast);
      assert(--cap > 0 && "run_until diverged");
    }
  }

  // luaC_fullgc：按种类分派（fullinc / fullgen）
  void full_gc(bool emergency = false) {
    bool old = emergency_;
    emergency_ = emergency;
    switch (kind_) {
      case Kind::Inc:
        full_inc();
        break;
      case Kind::GenMajor:
        kind_ = Kind::Inc;
        full_inc();
        kind_ = Kind::GenMajor;
        break;
      case Kind::GenMinor:
        full_gen();
        break;
    }
    emergency_ = old;
  }

  // luaC_changemode：进分代 = entergen（先跑完一轮增量原子再全员转老），
  // 出分代 = minor2inc
  void set_generational(bool on) {
    if (kind_ == Kind::GenMajor) kind_ = Kind::Inc;  // 名实归一
    if (on && kind_ != Kind::GenMinor) {
      enter_gen();
    } else if (!on && kind_ != Kind::Inc) {
      minor2inc(Kind::Inc);
    }
  }

  // ---------- 终结器（M5b-3：`__gc` 真的调 Lua 闭包） ----------
  using Finalizer = std::function<void(Collector&, GCObject*)>;
  /// **luaC_checkfinalizer**（lgc.c:1068）的对应物：把对象从 allgc 迁进 finobj
  /// 并置 FINALIZEDBIT。参考在 `lua_setmetatable` 里、且只在"新元表带 `__gc`"
  /// 时调它——判 `__gc` 要认得元方法名，那是 ltm 的事，所以本侧由
  /// `checkfinalizer_fn_` 钩子（装配期由 lua.vm 装）判完之后进来。
  /// 三条早退与参考逐条同：已有终结器 / 状态关闭中（GCSTPCLS）/ 无终结器。
  void check_finalizer(GCObject* o) {
    if (tofinalize(o) || closing_) return;  // 已有终结器 / 状态关闭中
    if (issweepphase(state_)) {
      makewhite(o);  // "sweep" 掉它
      if (sweepgc_ == &o->next)  // sweepgc 正指着它，不能移除
        sweepgc_ = sweeptolive(&allgc_);
    } else {
      correctpointers(o);
    }
    GCObject** p = &allgc_;
    while (*p != o) p = &(*p)->next;  // 出 allgc
    *p = o->next;
    o->next = finobj_;  // 入 finobj
    finobj_ = o;
    o->marked |= color::FINALIZED;
  }
  /// 等价 luaC_checkfinalizer **加一个 native 回调**：M1c 那时还不会"从 GC 里
  /// 调 Lua 闭包"，于是队列流转全真、只把调用桩成 native callback。
  /// M5b-3 之后 Lua `__gc` 走 `callgc_fn_`，这条留给单测（Collector 独立使用）。
  void set_finalizer(obj::Table* t, Finalizer fn) {
    GCObject* o = obj2gco(t);
    if (tofinalize(o) || closing_) return;  // 已有终结器 / 状态关闭中
    finalizers_[o] = std::move(fn);
    check_finalizer(o);
  }
  /// `__gc` 的调用钩子（参考 GCTM，lgc.c:968——它在 lgc.c 里直接 luaD_pcall）。
  /// 本侧 gc 认不得 VM（依赖方向 core←obj←gc←state），照 Ext 的老办法注入。
  /// 钩子自己负责：查 `__gc`、保护调用、0 结果、**不许 yield**、
  /// 报错只发警告然后吞掉（参考 luaE_warnerror："error in __gc (<msg>)"）。
  void set_callgc_fn(void (*fn)(Collector&, GCObject*)) { callgc_fn_ = fn; }
  /// lua_close 的收尾（参考 close_state → luaC_freeallobjects）：**VM 还活着
  /// 的时候**把待跑终结器跑完。没有它，程序结束时 `__gc` 永远不跑——
  /// gc.lua 末尾那句 `>>> closing state <<<` 就是判据（参考在 lua_close 里
  /// separatetobefnz + callallpendingfinalizers）。
  /// 由 `~VM` 调用（Collector 比 VM 活得久，等到它析构时 VM 已经没了，
  /// `fin::call_gc` 只能空转）。
  void close_state() {
    if (closing_) return;
    closing_ = true;               // GCSTPCLS：此后不再接受新终结器
    if (kind_ != Kind::Inc) minor2inc(Kind::Inc);
    separate_to_befnz(true);
    call_all_pending_finalizers();
  }

  /// "新元表带 `__gc` 吗"的判据钩子：set_metatable 末尾调，命中就 check_finalizer。
  /// 判它要认得元方法名表，那是 ltm 的事；gc 只认 tt。
  void set_checkfinalizer_fn(void (*fn)(Collector&, GCObject*, obj::Table*)) {
    checkfinalizer_fn_ = fn;
  }
  std::size_t pending_finalizers() const {
    std::size_t n = 0;
    for (GCObject* o = tobefnz_; o; o = o->next) n++;
    return n;
  }
  std::size_t finobj_count() const {
    std::size_t n = 0;
    for (GCObject* o = finobj_; o; o = o->next) n++;
    return n;
  }

  // ---------- 测试观测 ----------
  /// allgc 上指定 tt 的对象数。GC 接线的验收要按类型看"谁真的被回收了"，
  /// 光看总数会被串的数量淹没（每次 intern 都建串）。
  std::size_t count_of(std::uint8_t tag) const {
    std::size_t n = 0;
    for (GCObject* o = allgc_; o; o = o->next)
      if (o->tt == tag) n++;
    return n;
  }
  Age age_of(GCObject* o) const { return static_cast<Age>(getage(o)); }

  bool is_finalized(GCObject* o) const { return tofinalize(o); }

  /// 本进程报过几次 OOM。**包括被 pcall / coroutine.resume 吞掉的那些**——
  /// 那正是 `memcap.py` 需要的判据：帽下"结果和没帽时不一样"本身不是 bug，
  /// 只要程序确实缺过内存（参考同形：lua_resume 返回 LUA_ERRMEM，
  /// luaB_coresume 把它变成 (false, "not enough memory")，错误串压根到不了
  /// 输出）。只看输出里有没有 "not enough memory" 会把这些误判成结果被改变。
  std::size_t oom_count() const { return oom_count_; }
  /// "分配失败 → 紧急 full_gc → 重试成功"发生过几次（memcap 的靶心判据）
  std::size_t retry_count() const { return retry_count_; }

  /// **本 VM 的堆上限**（ADR-0008 档位节第四件硬隔离的宿主入口）。0 = 不设限。
  ///
  /// 语义照参考的"用户分配器返回 NULL"：超限就当作**分配失败**，于是
  /// `reallocate` 里那条已有的路径原样生效——先紧急全量 GC 再重试一次，仍然
  /// 不行才 `raise_oom`（抛 "not enough memory"）。**不新开第二条 OOM 通路**：
  /// 两条通路早晚会有一条少做一步（少清 debt、少记账、少抬根）。
  ///
  /// **为什么用"超限即失败"而不是"超限就报错"**：前者让"回收之后刚好够用"
  /// 这件正常的事自然发生（`retry_count` 数得到它），后者会把一次本可以成功的
  /// 分配判死。这也是 memcap.py 一直在验的那条路。
  ///
  /// 可以设成**小于当前用量**：那是宿主的错误配置，表现是下一次分配当场失败
  /// （干净地报 not enough memory），不是崩溃。判据里有一格钉这个。
  void set_mem_limit(std::size_t n) { limit_ = n; }
  std::size_t mem_limit() const { return limit_; }

  // ---------- 测试/验证接口 ----------
  std::size_t object_count() const {
    std::size_t n = 0;
    for (GCObject* o = allgc_; o; o = o->next) n++;
    return n;
  }
  bool in_allgc(const GCObject* o) const {
    for (GCObject* p = allgc_; p; p = p->next)
      if (p == o) return true;
    return false;
  }
  /// 存活判定须扫三条链：对象可能挂在 finobj（带终结器）或 tobefnz（待终结）
  bool is_alive(const GCObject* o) const {
    for (GCObject* p = allgc_; p; p = p->next)
      if (p == o) return true;
    for (GCObject* p = finobj_; p; p = p->next)
      if (p == o) return true;
    for (GCObject* p = tobefnz_; p; p = p->next)
      if (p == o) return true;
    return false;
  }
  bool is_dead(const GCObject* o) const {
    return o->marked & otherwhite();
  }
  /// 串表一致性：逐链走查，节点数 == nuse，且每节点 hash%size == 所在桶
  bool strt_check() const {
    std::size_t count = 0;
    for (std::size_t b = 0; b < strt_.size(); b++)
      for (auto* ts = strt_[b]; ts != nullptr; ts = ts->u.hnext) {
        if (ts->hash % strt_.size() != b) return false;
        if (!ts->is_shr()) return false;  // 长串不入串表
        ++count;
      }
    return count == strt_nuse_;
  }
  bool obj_is_white(const GCObject* o) const { return iswhite(o); }
  std::size_t converge_rounds() const { return converge_rounds_; }
  bool obj_is_black(const GCObject* o) const { return isblack(o); }
  std::int64_t total_bytes() const { return totalbytes_ - debt_; }

  // GC 校验模式（风险登记册）：不变式期内黑不得**强**指白。
  // 弱边（mode≠0 的表）合法地可指白——那正是"弱"的含义，跳过。
  /// 三色不变式自检：不变式期内（state_ ≤ Atomic）**黑对象不得指白**。
  /// **返回违规计数，自己不 abort**：两个构建都是 RelWithDebInfo（-DNDEBUG），
  /// assert 会被整个编掉，那时这张网等于不存在——而"已经有一张自检网"这件事
  /// 本身会造出假的信心，比没有网更糟。所以把判定交回调用方：单测断言计数
  /// （含"摘掉屏障必须数到 >0"的负对照），vmdriver 的 --inv-check 收到非 0
  /// 才 abort（语料/asan 战役要的是响在当场）。
  ///
  /// M5b-2b 缺口 ⑤：旧版只查 VTABLE，而闭包/上值/线程/proto 在 M5b-2a 之后
  /// 都挂在 allgc 上，对它们完全瞎。
  /// **复用标记侧那条枚举**（表走 visit_table_entries，其余走 ext_.traverse），
  /// 不另写 switch：枚举一旦分叉，就变成"标记知道、自检不知道"，这张网会恰好
  /// 漏掉它最该抓的东西。
  /// 三类天然豁免：
  ///   * 非黑对象（不变式只管黑对象的孩子）——开态上值恒灰，被这条自动挡掉；
  ///   * 弱表（t->mode != 0）：弱引用指白合法，参考同；
  ///   * 线程栈 top 以上的槽：traverse_thread 只扫 [0, top)，继承它的判据。
  /// 一处已知的不纯：traverse_thread 在原子阶段会把 top 以上清成 nil。那动作
  /// 幂等、且本就是原子阶段要做的事，复用可以接受（只会多清不会漏清，而清死
  /// 切片反过来是暴露"越顶读"的探测器，不掩盖问题）。
  std::size_t check_invariant() {
    if (!keepinvariant(state_)) return 0;
    // **三色不变式在分代 minor 下不成立，而且不是 GC 错了。**
    // minor 收集结束后（finishgencycle）状态回到 Propagate，于是
    // `keepinvariant()` 为真；但那一刻的**正常**布局就是"老对象全黑、
    // 新对象全白"（sweepgen 把幸存者着回 white|G_SURVIVAL，老对象保持黑色）。
    // 拿"黑不得指白"去查，查到的全是正常态——实测 --gc-gen --gc-stress
    // --inv-check 一开就 26 例"违规"，父对象 tt=VPROTO，全是常量表。
    //
    // 分代下真正的不变式是**按 age 而不是按颜色**的：
    //   "非 touched 的老对象不得指年轻对象"
    // （屏障的职责就是违反它的瞬间把老对象降级成 TOUCHED1 挂回 grayagain）。
    // 那条值得单独写一张网，但它不是这张，也还没写——记进 PLAN 的已知缺口，
    // 别用"这里返回 0"糊成"分代下自检通过"。
    if (kind_ == Kind::GenMinor) return 0;
    inv_violations_ = 0;
    inv_checking_ = true;
    for (GCObject* o = allgc_; o; o = o->next) {
      if (!isblack(o)) continue;
      inv_parent_ = o;
      if (o->tt == tt::VTABLE) {
        obj::Table* t = obj::gco2t(o);
        if (mode_of(t) != 0) continue;  // 弱表豁免（判据与 traverse_table 同源）
        mark_object(t->metatable ? obj2gco(t->metatable) : nullptr);
        visit_table_entries(t);
      } else if (o->tt == tt::VSHRSTR || o->tt == tt::VLNGSTR) {
        // **串无引用**（really_mark:1622 同一判据），不交给 ext_ 钩子。
        // 第八批给弱表加元表之后，gc_tests 里第一次出现"check_invariant 撞上串"，
        // 而独立使用的 Collector 没装钩子 ⇒ 空指针调用直接 SEGV。
        // 教训：**自检的对象类型知识必须与 really_mark 同源**，否则它比标记多知道
        // 或少知道一些类型，前者炸在测试里、后者炸成静默漏检。
      } else {
        ext_.traverse(*this, o);
      }
    }
    inv_parent_ = nullptr;
    inv_checking_ = false;
    return inv_violations_;
  }

 private:
  static constexpr int GCSWEEPMAX = 20;  // lgc.h

  // ---- 颜色工具（lgc.h） ----
  std::uint8_t white() const { return currentwhite_ & color::WHITEBITS; }
  std::uint8_t otherwhite() const { return currentwhite_ ^ color::WHITEBITS; }
  void makewhite(GCObject* o) const {
    o->marked = (o->marked & ~color::MASKCOLORS) | white();
  }
  void set2gray(GCObject* o) const { o->marked &= ~color::MASKCOLORS; }
  void set2black(GCObject* o) const {
    o->marked = (o->marked & ~color::MASKCOLORS) | color::BLACK;
  }
  void nw2black(GCObject* o) const {  // 非白 → 置黑
    assert(!iswhite(o));
    o->marked |= color::BLACK;
  }
  // age（lgc.h getage/setage/isold，marked 低 3 位）
  static std::uint8_t getage(GCObject* o) { return o->marked & color::AGEBITS; }
  static void setage(GCObject* o, std::uint8_t a) {
    o->marked = (o->marked & ~color::AGEBITS) | a;
  }
  static bool isold(GCObject* o) { return getage(o) > G_SURVIVAL; }
  // changewhite（lgc.h:102）：翻转两个白位（死串复活用）
  static void changewhite(GCObject* o) { o->marked ^= color::WHITEBITS; }

  // ---------- 字符串机器（lstring.c 忠实移植） ----------
  // STRCACHE（luaS_new 的按 C 指针缓存）不移植：纯性能件、不可观测，
  // 且其 clearcache 只服务 API 串——M6 若接宿主字符串再议。
  // memerrmsg/fixedgc：错误消息预分配随 lerr 落地。

  /// internshrstr（lstring.c:214）：桶链查找，命中死串则复活
  obj::TString* internshrstr(const char* str, std::size_t l) {
    std::uint32_t h = hash_shr(str, l, seed_);
    std::size_t idx = h % strt_.size();  // lmod
    for (auto* ts = strt_[idx]; ts != nullptr; ts = ts->u.hnext) {
      if (l == static_cast<std::size_t>(static_cast<std::uint8_t>(ts->shrlen)) &&
          std::memcmp(str, ts->data(), l) == 0) {
        if (is_dead(ts)) changewhite(ts);  // 已死未清（翻白后清扫前）→ 复活
        return ts;
      }
    }
    if (strt_nuse_ >= strt_.size()) {  // 负载满 → growstrtab
      if (strt_.size() <= MAXSTRTB / 2) resize_strt(strt_.size() * 2);
      idx = h % strt_.size();  // 新尺寸重定位桶
    }
    auto* ts = static_cast<obj::TString*>(
        new_object(tt::VSHRSTR, obj::size_strshr(l)));
    ts->hash = h;
    ts->extra = 0;
    ts->shrlen = static_cast<std::int8_t>(l);
    ts->data()[l] = '\0';  // 先写终止符再 memcpy（lstring.c:239 顺序）
    std::memcpy(ts->data(), str, l);
    ts->u.hnext = strt_[idx];
    strt_[idx] = ts;
    strt_nuse_++;
    return ts;
  }

  /// luaS_createlngstrobj（lstring.c:178）：hash 预置 seed（惰性哈希起点），
  /// contents 指头后内联数据；调用方 memcpy 填充。
  obj::TString* createlngstrobj(std::size_t l) {
    auto* ts = static_cast<obj::TString*>(
        new_object(tt::VLNGSTR, obj::size_strlng(l)));
    ts->hash = seed_;
    ts->extra = 0;
    ts->shrlen = obj::LSTRREG;
    ts->u.lnglen = l;
    ts->contents = reinterpret_cast<char*>(ts) + offsetof(obj::TString, falloc);
    ts->contents[l] = '\0';
    return ts;
  }

  /// tablerehash（lstring.c:72）：清空新槽位，把 [0,osize) 的链逐串迁到
  /// 新桶（nsize 可小于 osize——收缩前先"去占据"）
  void tablerehash(std::size_t osize, std::size_t nsize) {
    for (std::size_t i = osize; i < nsize; i++) strt_[i] = nullptr;
    for (std::size_t i = 0; i < osize; i++) {
      auto* p = strt_[i];
      strt_[i] = nullptr;
      while (p != nullptr) {
        auto* hnext = p->u.hnext;
        std::size_t h = p->hash % nsize;
        p->u.hnext = strt_[h];
        strt_[h] = p;
        p = hnext;
      }
    }
  }

  /// luaS_resize（lstring.c:96）：收缩先去占据；扩容先 resize 再重排。
  /// C 的 realloc 失败保原表——vector 增长走宿主分配器（同 gray 名单纪律），
  /// nsize==0 视同失败保原表（防 lmod 除零）。
  void resize_strt(std::size_t nsize) {
    std::size_t osize = strt_.size();
    if (nsize == 0 || nsize == osize) return;
    if (nsize < osize) tablerehash(osize, nsize);
    strt_.resize(nsize, nullptr);
    if (nsize > osize) tablerehash(osize, nsize);
  }

  /// luaS_remove（lstring.c:192）：free 时从桶链摘除（strt 是索引非根集）
  void remove_from_strt(obj::TString* ts) {
    std::size_t idx = ts->hash % strt_.size();
    obj::TString** p = &strt_[idx];
    while (*p != ts) p = &(*p)->u.hnext;
    *p = (*p)->u.hnext;
    strt_nuse_--;
  }

  /// checkSizes（lgc.c:935）：串表稀疏（nuse < size/4）则减半
  void check_sizes() {
    if (!emergency_ && strt_nuse_ < strt_.size() / 4)
      resize_strt(strt_.size() / 2);
  }

  // ---------- UTable：0-based 混合哈希（ltable.c 忠实移植） ----------
  // 方言平移规则（M2 边界规则重推，对拍协议见 ADR-0009 / refdriver.c）：
  //   * 数组部分持键 0..asize-1（参考 1..asize）；
  //   * border（#t）双方程均为"元素个数"，数值不变——1-based 的"键 j"
  //     在 0-based 侧是"键 j-1"，hash_search/binsearch 内部以 count 为轴，
  //     键查找处做 count→key 换算；
  //   * 遍历索引（findindex/luaH_next）：数组键 k ↔ 索引 k+1（0 是哨兵），
  //     哈希节点 j ↔ asize+j+1——ltable.c:368 的 `+1` 泄漏点就此移除；
  //   * countint/numusearray 按"所需容量 key+1"入 ceillog2 切片；
  //   * hashint/hashmod/hashpow2/hashboolean 公式原样（施于方言键）——
  //     物理落位逐位对齐是 pairs 顺序对拍的前提。
  // 布局简化（记录在案）：Node={Value,Value,int}（参考紧凑 NodeKey）、
  // 数组用 Value[] 且 nil=空（参考分离 tag 字节 + Limbox lastfree 前置）。
  static constexpr std::uint64_t MAXASIZE = 1ull << 31;  // ltable.c:84（2^MAXABITS）
  /// MAXHBITS（ltable.c:91 = MAXABITS - 1）：哈希部分的上限。
  static constexpr std::uint32_t kMaxHBits = 30;

  /// setnodevector（ltable.c）的容量闸门：`ceillog2(size) > MAXHBITS` 直接报
  /// "table overflow"，**必须在分配之前**——否则 `table.create(0, 2^30+1)` 会先
  /// 去申请 2^31 个节点并把它们逐个初始化（实测参考在分配前就报错）。
  /// 这条从 Lua 侧可达，是 M6 第八批 `table.create` 带来的（ADR-0012 站点 #21）：
  /// 官方 sort.lua:41 `checkerror("table overflow", table.create, 0, 2^31-1)`。
  std::uint32_t checked_hash_size(std::uint32_t nsize) {
    if (nsize == 0) return 0;
    const std::uint32_t lsize = ceillog2(nsize);
    if (lsize > kMaxHBits) raise_error("table overflow");
    return 1u << lsize;  // 向上取整到 2 的幂
  }
  /// luaH_resize:720 的数组闸门。`table.create` 把参数夹在 INT_MAX 以内，而
  /// MAXASIZE = 2^31 > INT_MAX，所以这条**从 Lua 侧不可达**；照抄是为了让
  /// "容量→报错"这条机制在本侧存在（negctl 有变异），不是为了让网跑到它。
  void check_array_size(std::uint64_t asize) {
    if (asize > MAXASIZE) raise_error("table overflow");
  }

  static std::uint32_t ceillog2(std::uint32_t x) {  // luaO_ceillog2（lobject.c）
    return x <= 1 ? 0 : 32u - static_cast<std::uint32_t>(__builtin_clz(x - 1));
  }

  static std::uint32_t hashfloat(double n) {  // l_hashfloat（ltable.c:168）
    int e;
    n = std::frexp(n, &e) * -static_cast<double>(INT_MIN);
    if (!std::isfinite(n)) return 0;  // inf/-inf/NaN
    const std::int64_t ni = static_cast<std::int64_t>(n);
    const std::uint32_t u =
        static_cast<std::uint32_t>(e) + static_cast<std::uint32_t>(ni);
    return u <= static_cast<std::uint32_t>(INT_MAX) ? u : ~u;
  }

  /// lerr 接线（M5a）：收集器只报事件，错误值的构造（intern + 压栈 +
  /// Raise{真实槽}）归上层 VM。未接线时兜底抛槽 0（gc_tests 语义不变）。
  std::function<void(Collector&, const char* msg)> error_fn;
  /// 外部类型 id → 短名。gc 认得 tt 常量但认不得 VM 的注册表（依赖方向），
  /// 所以经装配期注入（同 `Collector::Ext` 的裸函数指针那套理由）。
  std::function<std::string(std::uint32_t)> extern_name_fn;
  [[noreturn]] void raise_error(const char* msg) {
    if (error_fn) error_fn(*this, msg);  // 必抛
    throw lua::Raise{lua::SlotIndex{0}, lua::DeoptReason::Error};
  }

  /// 浮点整值键归一为整数键（luaH_get/luaH_pset 入口）。**仅 NaN 报错**
  /// （luaH_newkey：inf 与非整浮点同为合法浮点键）；get 侧 NaN 恒缺席。
  /// -0.0 → 0（== 忽略符号，与 lua_numbertointeger 一致）。
  Value normkey(const Value& k, bool forset) {
    if (k.tt == tt::VNUMFLT) {
      const double n = k.payload.n;
      if (std::isnan(n)) {
        if (forset) raise_error("table index is NaN");
      } else if (std::isfinite(n)) {
        const auto i = static_cast<std::int64_t>(n);
        if (static_cast<double>(i) == n) {
          Value r;
          set_int(&r, i);
          return r;
        }
      }
    }
    return k;
  }

  static bool eqstr_keys(const Value& a, const Value& b) {
    auto* ta = obj::gco2ts(gc_value(&a));
    auto* tb = obj::gco2ts(gc_value(&b));
    return ta->view() == tb->view();
  }

  obj::Node* mainposition(obj::Table* t, const Value& key) {  // mainpositionTV:188
    const std::uint32_t mod = (t->nsize - 1u) | 1u;  // hashmod 模（非 2 幂混合）
    const std::uint32_t pw2 = t->nsize - 1u;         // hashpow2 掩码（lmod）
    switch (tt::novariant(key.tt)) {
      case tt::TNUMBER: {
        if (key.tt == tt::VNUMINT) {
          const std::uint64_t ui =
              static_cast<std::uint64_t>(key.payload.i);
          return t->node +
                 static_cast<std::uint32_t>(ui % mod);  // hashint 两分支同式
        }
        return t->node + (hashfloat(key.payload.n) % mod);  // hashmod
      }
      case tt::TSTRING: {
        auto* ts = obj::gco2ts(gc_value(&key));
        const std::uint32_t h = ts->is_shr() ? ts->hash : hash_long(ts);
        return t->node + (h & pw2);  // hashpow2
      }
      case tt::TBOOLEAN:  // hashboolean(t,p) = hashpow2(t, p)，p ∈ {0,1}
        return t->node +
               ((key.tt == tt::VTRUE ? 1u : 0u) & pw2);
      case tt::TEXTERN:
      case tt::TEXTERN_OWNED:
      case tt::TEXTERN_SHARED: {
        // 外部值按 (类型身份, 值) 哈希。**必须带 type_id**：否则 entity(5) 与
        // 另一个类型的 5 会撞成同一个键——那是静默的语义错误，不是性能问题。
        // 聚合体在这里是**读**路径（`t[v]` 取不到就返回 nil，与参考对表键的
        // 处理一致）；写路径由 t_set 拒绝。
        return t->node +
               static_cast<std::uint32_t>(extern_hash(key) % mod);
      }
      default: {  // GC 对象键（含 DEADKEY 残影）：hashpointer，地址依赖
        const std::uint64_t p = static_cast<std::uint64_t>(
            reinterpret_cast<std::uintptr_t>(gc_value(&key)) >> 4);
        return t->node + static_cast<std::uint32_t>(p % mod);
      }
    }
  }

  static bool equalkey(const Value& k1, const obj::Node* n2,
                       bool deadok) {  // equalkey:252
    const Value& k2 = n2->key;
    if (k1.tt != k2.tt) {
      if (is_string(&k2) && is_string(&k1)) return eqstr_keys(k1, k2);
      if (deadok && n2->key_is_dead() && k1.is_collectable())
        return gc_value(&k1) == gc_value(&k2);  // 死键假阳性可容忍（C 注释）
      return false;
    }
    switch (tt::novariant(k1.tt)) {
      case tt::TNIL:
      case tt::TBOOLEAN:
        return true;
      case tt::TNUMBER:
        return k1.tt == tt::VNUMINT ? k1.payload.i == k2.payload.i
                                    : k1.payload.n == k2.payload.n;
      case tt::TSTRING: {
        auto* ta = obj::gco2ts(gc_value(&k1));
        auto* tb = obj::gco2ts(gc_value(&k2));
        return ta == tb ? true : eqstr_keys(k1, k2);  // 短串指针即内容
      }
      case tt::TEXTERN:
      case tt::TEXTERN_OWNED:
      case tt::TEXTERN_SHARED:
        return extern_equal(k1, k2);
      default:
        return gc_value(&k1) == gc_value(&k2);
    }
  }

  obj::Node* getnode(obj::Table* t, const Value& key, bool deadok) {
    if (t->nsize == 0) return nullptr;  // dummynode：恒缺席
    obj::Node* n = mainposition(t, key);
    for (;;) {
      if (equalkey(key, n, deadok)) return n;
      const int nx = n->next;
      if (nx == 0) return nullptr;
      n += nx;
    }
  }
  const Value* getgeneric(obj::Table* t, const Value& key, bool deadok) {
    obj::Node* n = getnode(t, key, deadok);
    return n == nullptr ? nullptr : &n->value;
  }

  /// getfreepos（ltable.c:828）：≥8 节点用 lastfree 反向游标（持久推进），
  /// 否则线性反向找——落位选择影响物理节点序，必须逐位忠实
  obj::Node* getfreepos(obj::Table* t) {
    if (t->nsize >= 8) {  // haslastfree（LIMFORLAST=3）
      while (t->lastfree > t->node) {
        obj::Node* free = --t->lastfree;
        if (free->key_nil()) return free;
      }
    } else {
      std::uint32_t i = t->nsize;
      while (i--) {
        obj::Node* free = &t->node[i];
        if (free->key_nil()) return free;
      }
    }
    return nullptr;
  }

  /// insertkey（ltable.c:858）：Brent 变体碰撞解决——主位被占则找空位；
  /// 占位者若不在自己主位则整体挪走（链重接），否则新者挂链尾
  bool insertkey(obj::Table* t, const Value& key, const Value* value) {
    if (t->nsize == 0) return false;  // isdummy：共享空节点不可动，直接求扩
    obj::Node* mp = mainposition(t, key);
    if (!is_empty(&mp->value)) {  // 主位被占？
      obj::Node* f = getfreepos(t);
      if (f == nullptr) return false;
      obj::Node* othern = mainposition(t, mp->key);
      if (othern != mp) {  // 占位者不在自己主位 → 它搬去空位
        while (othern + othern->next != mp) othern += othern->next;  // 找前驱
        othern->next = static_cast<int>(f - othern);
        *f = *mp;  // 整节点拷贝（next 一并搬）
        if (mp->next != 0) {
          f->next += static_cast<int>(mp - f);
          mp->next = 0;
        }
        set_empty(&mp->value);
      } else {  // 占位者在主位 → 新者挂到空位、接链
        if (mp->next != 0)
          f->next = static_cast<int>((mp + mp->next) - f);
        mp->next = static_cast<int>(f - mp);
        mp = f;
      }
    }
    mp->key = key;
    assert(is_empty(&mp->value));
    mp->value = *value;
    return true;
  }

  /// luaH_newkey（ltable.c:913）：插不进 → rehash → 重放插入
  void newkey(obj::Table* t, const Value& key, const Value* value) {
    if (!insertkey(t, key, value)) {
      rehash(t, key);
      newcheckedkey(t, key, value);
    }
    barrier_back(obj2gco(t), &key);  // C: luaC_barrierback(t, key)
  }

  /// newcheckedkey（ltable.c:901）：resize 重放专用——数组归属直写
  void newcheckedkey(obj::Table* t, const Value& key, const Value* value) {
    if (key.tt == tt::VNUMINT) {
      const auto k = key.payload.i;
      if (k >= 0 && static_cast<std::uint64_t>(k) < t->asize) {
        t->array[k] = *value;  // obj2arr：条目本就在表里，无屏障（C 注释）
        return;
      }
    }
    [[maybe_unused]] const bool done = insertkey(t, key, value);
    assert(done);  // 新哈希必有空位
  }

  // ---- rehash 计数族（ltable.c:425-560，0-based 切片重推） ----
  struct Counters {
    std::uint32_t total = 0;
    std::uint32_t na = 0;
    int deleted = 0;
    std::uint32_t nums[32] = {};  // MAXABITS+1；nums[lg]：容量需求入 2^lg 切片
  };
  static bool arrayXhash(std::uint32_t na_, std::uint32_t nh) {  // ltable.c:435
    return static_cast<std::size_t>(na_) <= static_cast<std::size_t>(nh) * 3;
  }
  /// countint（0-based）：键 k 需容量 k+1，入 ceillog2(k+1) 切片
  void countint(std::int64_t key, Counters& ct) {
    if (key >= 0 && static_cast<std::uint64_t>(key) < MAXASIZE) {
      ct.nums[ceillog2(static_cast<std::uint32_t>(key + 1))]++;
      ct.na++;
    }
  }
  /// numusearray（0-based 直写版，与参考切片扫描等价）：数组键 k 入
  /// ceillog2(k+1) 切片
  void numusearray(obj::Table* t, Counters& ct) {
    for (std::uint32_t k = 0; k < t->asize; k++)
      if (!is_empty(&t->array[k])) {  // tagisempty（ltable.c numusearray）
        ct.nums[ceillog2(k + 1)]++;
        ct.na++;
        ct.total++;
      }
  }
  void numusehash(obj::Table* t, Counters& ct) {  // numusehash:521
    std::uint32_t total = 0;
    for (std::uint32_t i = 0; i < t->nsize; i++) {
      obj::Node* n = &t->node[i];
      if (is_empty(&n->value)) {
        assert(!n->key_nil());  // rehash 只在无空位时发生：空值必为删除残骸
        ct.deleted = 1;
      } else {
        total++;
        if (n->key.tt == tt::VNUMINT) countint(n->key.payload.i, ct);
      }
    }
    ct.total += total;
  }
  unsigned computesizes(Counters& ct) {  // computesizes:446 原样
    unsigned a = 0, na = 0, optimal = 0;
    unsigned twotoi = 1;
    for (int i = 0; twotoi > 0 && arrayXhash(twotoi, ct.na);
         i++, twotoi <<= 1) {  // i≤31（2^31 后回绕 0 终止），nums 恒在界内
      const std::uint32_t nums = ct.nums[i];
      a += nums;
      if (nums > 0 && arrayXhash(twotoi, a)) {
        optimal = twotoi;
        na = a;
      }
    }
    ct.na = na;
    return optimal;
  }
  /// rehash（ltable.c:761）
  void rehash(obj::Table* t, const Value& ek) {
    Counters ct;
    ct.total = 1;  // 新键
    if (ek.tt == tt::VNUMINT) countint(ek.payload.i, ct);
    numusehash(t, ct);
    std::uint32_t asize;
    if (ct.na == 0)
      asize = t->asize;  // 无数组候选：数组部分原样保留
    else {
      numusearray(t, ct);
      asize = computesizes(ct);
    }
    std::uint32_t nsize = ct.total - ct.na;  // 非数组键全入哈希
    if (ct.deleted) nsize += nsize >> 2;  // 插删交替：留 1/4 余量防抖
    resize(t, asize, nsize);
  }

  // ---- resize 族（ltable.c:602-748） ----
  obj::Node* alloc_nodes(std::uint32_t& size) {  // setnodevector 分配半部
    size = checked_hash_size(size);
    if (size == 0) return nullptr;
    auto* nd = static_cast<obj::Node*>(
        reallocate(nullptr, 0, size * sizeof(obj::Node)));
    for (std::uint32_t i = 0; i < size; i++) {
      set_nil(&nd[i].key);
      set_empty(&nd[i].value);
      nd[i].next = 0;
    }
    return nd;
  }
  void free_nodes(obj::Node* nd, std::uint32_t size) {
    if (nd) reallocate(nd, size * sizeof(obj::Node), 0);
  }
  void reinsert_old_slice(obj::Table* t, std::uint32_t oldasize,
                          std::uint32_t newasize) {  // reinsertOldSlice:675
    for (std::uint32_t i = newasize; i < oldasize; i++)
      if (!is_empty(&t->array[i])) {  // tagisempty
        Value key;
        set_int(&key, static_cast<std::int64_t>(i));  // Dialect: pos-site
                                                      // （+1 移除）
        insertkey(t, key, &t->array[i]);
      }
  }
  void clear_new_slice(obj::Table* t, std::uint32_t oldasize,
                       std::uint32_t newasize) {  // clearNewSlice:693
    for (std::uint32_t i = oldasize; i < newasize; i++) set_nil(&t->array[i]);
  }
  void reinsert_hash(obj::Table* t, obj::Node* onode, std::uint32_t onsize) {
    for (std::uint32_t j = 0; j < onsize; j++)  // reinserthash:637，物理序重放
      if (!is_empty(&onode[j].value))
        newcheckedkey(t, onode[j].key, &onode[j].value);
  }
  /// luaH_resize（ltable.c:715）：操作次序与 C 严格一致（落位依赖表状态）
  void resize(obj::Table* t, std::uint32_t newasize, std::uint32_t nhsize) {
    const std::uint32_t oldasize = t->asize;
    check_array_size(newasize);  // luaH_resize:720（在动任何东西之前）
    obj::Node* onode = t->node;
    const std::uint32_t onsize = t->nsize;
    // 1. 新哈希部分（setnodevector 进 newt；失败上抛，表原封不动）
    std::uint32_t nnsize = nhsize;
    obj::Node* nnode = alloc_nodes(nnsize);
    // 2. 数组收缩：消失切片重插入新哈希（exchangehashpart 换入换出，
    //    node+nsize+lastfree 三位一体）
    if (newasize < oldasize) {
      obj::Node* sn = t->node;
      const std::uint32_t ss = t->nsize;
      obj::Node* sl = t->lastfree;
      t->node = nnode;
      t->nsize = nnsize;
      t->lastfree = nnode == nullptr ? nullptr : nnode + nnsize;
      reinsert_old_slice(t, oldasize, newasize);
      nnode = t->node;  // 回抄（reinsert 不改哈希尺寸）
      nnsize = t->nsize;
      t->node = sn;
      t->nsize = ss;
      t->lastfree = sl;
    }
    // 3. 数组 realloc（失败：释放新哈希后上抛，C 的 luaM_error 路径）
    Value* na = nullptr;
    try {
      na = static_cast<Value*>(
          reallocate(t->array, oldasize * sizeof(Value),
                     newasize * sizeof(Value)));
    } catch (...) {
      free_nodes(nnode, nnsize);
      throw;
    }
    // 4. 装新哈希、清新增切片、重放旧哈希（物理序）、最后释放旧哈希
    t->node = nnode;
    t->nsize = nnsize;
    t->lastfree = nnode == nullptr ? nullptr : nnode + nnsize;
    t->array = na;
    t->asize = newasize;
    if (na != nullptr) t->lenhint = newasize / 2u;  // 初始提示（ltable.c:745）
    clear_new_slice(t, oldasize, newasize);
    reinsert_hash(t, onode, onsize);
    free_nodes(onode, onsize);
  }

  // ---- 查找 / 遍历 / 长度（luaH_get / luaH_next / luaH_getn） ----
  bool hash_key_absent(obj::Table* t, std::uint64_t key0) {  // 0-based 整数键
    Value k;
    set_int(&k, static_cast<std::int64_t>(key0));
    const Value* v = getgeneric(t, k, false);
    return v == nullptr || is_empty(v);
  }
  std::uint32_t binsearch(obj::Table* t, std::uint32_t i, std::uint32_t j) {
    while (j - i > 1u) {
      const std::uint32_t m = (i + j) / 2;
      if (is_empty(&t->array[m - 1]))  // count m ↔ 键 m-1（Dialect 换算点）
        j = m;
      else
        i = m;
    }
    return i;
  }
  /// hash_search（ltable.c:1241）：seed 随机探测逐位照抄——j 保持 count
  /// 语义（与 1-based border 数值同），键查找处换算 j ↔ 键 j-1
  std::uint64_t hash_search(obj::Table* t, std::uint32_t asize) {
    std::uint64_t i = static_cast<std::uint64_t>(asize) + 1;  // 调用者保证键 asize 在场
    std::uint32_t rnd = seed_;
    const std::uint32_t n = (asize > 0) ? ceillog2(asize) : 0;
    const std::uint32_t mask = (1u << n) - 1;
    const std::uint32_t incr = (rnd & mask) + 1;
    std::uint64_t j =
        (incr <= static_cast<std::uint64_t>(INT64_MAX) - i) ? i + incr : i + 1;
    rnd >>= n;  // 已消费 n 位
    while (!hash_key_absent(t, j - 1)) {
      i = j;
      if (j <= static_cast<std::uint64_t>(INT64_MAX) / 2 - 1) {
        j = j * 2 + (rnd & 1);  // 试 2j 或 2j+1
        rnd >>= 1;
      } else {
        j = static_cast<std::uint64_t>(INT64_MAX);
        if (hash_key_absent(t, j - 1))
          break;  // 缺席，j 即界外
        else
          return j;  // 怪例：maxinteger 本身是 border
      }
    }
    while (j - i > 1u) {  // 收尾二分
      const std::uint64_t m = (i + j) / 2;
      if (hash_key_absent(t, m - 1))
        j = m;
      else
        i = m;
    }
    return i;
  }
  std::uint32_t findindex(obj::Table* t, const Value& key) {  // findindex:343
    if (is_nil(&key)) return 0;  // 遍历起点
    if (key.tt == tt::VNUMINT) {
      const auto k = key.payload.i;
      if (k >= 0 && static_cast<std::uint64_t>(k) < t->asize)
        return static_cast<std::uint32_t>(k) + 1;  // 遍历索引=键+1（0 哨兵）
    }
    if (obj::Node* n = getnode(t, key, true))  // deadok：next 允许死键残影
      return t->asize + static_cast<std::uint32_t>(n - t->node) + 1;
    raise_error("invalid key to 'next'");  // 参考 luaH_next 经 findindex 报错
  }

  [[noreturn]] void raise_oom() {
    ++oom_count_;  // 供 harness 判别"这一跑到底有没有真的缺过内存"（见 memcap.py）
    // 宪法 4：分配失败是非局部退出；消息 = 参考预分配的 memerrmsg
    // （"not enough memory"，无位置前缀——error_fn 侧对 OOM 特判）。
    // **消息串必须预先 intern 好**：这里已经分配不出来了，而 error_plain 会
    // 去 intern 消息 → 又调 reallocate → 又失败 → 又 raise_oom，无限递归到
    // 栈溢出（asan 实测 stack-overflow）。见 setup 里 error_fn 的 OOM 分支。
    raise_error("not enough memory");
  }

 public:
  /// 参考 luaS_init 预 intern `G->memerrmsg` 的对应物：在**内存还够**的时候
  /// （VM 装配期）把 OOM 消息做成常驻的 interned 串，抛 OOM 时直接推它，
  /// 全程零分配。它同时是自己的根——短串没根就会被回收。
  /// `__mode` 的名字要**装配期**备好：`mode_of` 在**标记期**被调用，而标记期
  /// 不许分配（一分配就可能触发回收，回收又在标记期）。与 init_memerrmsg 同一个
  /// 道理、同一批调用点（vm.cppm 的装配尾部）。
  void init_mode_name() {
    if (mode_name_ != nullptr) return;
    mode_name_ = new_string("__mode");
    add_root(reinterpret_cast<GCObject*>(mode_name_));  // 常驻根
  }

  void init_memerrmsg() {
    obj::TString* ts = new_string("not enough memory");
    GCObject* o = reinterpret_cast<GCObject*>(ts);
    add_root(o);  // 常驻根：OOM 消息在任何时刻都必须可用
    set_gc(&memerrmsg_, o);
    has_memerrmsg_ = true;
  }
  /// 参考 `luaD_seterrorobj` 的 `LUA_ERRERR` 分支：`error in error handling`。
  ///
  /// **与 memerrmsg 同一个道理，而且更硬**：`errerr` 只在"栈已经到顶"或
  /// "msgh 嵌套快把原生栈吃完"时被调用，那一刻再 `new_string` 一次就可能
  /// 触发回收（回收自己也要栈/内存），更糟的是 `vmdriver` 实测过
  /// `errerr → push → ensure → errerr` 的无限递归，进程直接 SIGSEGV。
  /// 所以这条串必须在装配期就 intern 好、挂成常驻根，抛错路径全程零分配。
  void init_errerrmsg() {
    if (has_errerrmsg_) return;
    obj::TString* ts = new_string("error in error handling");
    GCObject* o = reinterpret_cast<GCObject*>(ts);
    add_root(o);  // 常驻根：错误处理路径任何时刻都要能用
    set_gc(&errerrmsg_, o);
    has_errerrmsg_ = true;
  }
  bool has_errerrmsg() const { return has_errerrmsg_; }
  const Value& errerrmsg() const { return errerrmsg_; }

  obj::TString* mode_name_ = nullptr;  // 预 intern 的 "__mode"（见 init_mode_name）
  bool has_memerrmsg() const { return has_memerrmsg_; }
  const Value& memerrmsg() const { return memerrmsg_; }

  /// 锚点表要在**装配期**建好（理由见 anchor_table 的注释）：VM 装配时内存还
  /// 够，且没有对象只活在 C++ 局部里。与 init_memerrmsg 同一批、同一个道理。
  void init_anchor_table() {
    if (anchor_built_) return;
    anchor_table();
    anchor_built_ = true;
  }

 private:

  // 对象尺寸（lgc.c objsize:113）——GCmarked 记账与 free 的 osize 提示
  std::int64_t objsize(GCObject* o) const {
    switch (o->tt) {
      case tt::VTABLE: {
        auto* t = obj::gco2t(o);
        return static_cast<std::int64_t>(sizeof(obj::Table)) +
               static_cast<std::int64_t>(t->asize) * sizeof(Value) +
               static_cast<std::int64_t>(t->nsize) * sizeof(obj::Node);
      }
      case tt::VSHRSTR:
        return static_cast<std::int64_t>(
            obj::size_strshr(obj::gco2ts(o)->len()));
      case tt::VLNGSTR:
        return static_cast<std::int64_t>(
            obj::size_strlng(obj::gco2ts(o)->u.lnglen));  // objsize:149
      case tt::VUSERDATA: {  // objsize:130
        auto* u = obj::gco2u(o);
        return static_cast<std::int64_t>(obj::sizeudata(u->nuvalue, u->len));
      }
      default:
        // 外部类型（闭包/上值/线程/proto）；没装钩子时按 0 记账——参考此处
        // lua_assert(0)，本侧靠 really_mark 的断言兜住未知类型
        return ext_.size ? ext_.size(o) : 0;
    }
  }

  // ---- 标记（lgc.c reallymarkobject:339） ----
  void mark_value(const Value* v) {
    if (inv_checking_) {
      if (v->is_collectable() && iswhite(gc_value(v))) fail_inv(inv_parent_);
      return;
    }
    if (v->is_collectable() && iswhite(gc_value(v)))
      really_mark(gc_value(v));
  }
  void mark_object(GCObject* o) {
    if (inv_checking_) {
      if (o && iswhite(o)) fail_inv(inv_parent_);
      return;
    }
    if (o && iswhite(o)) really_mark(o);
  }
  void really_mark(GCObject* o) {
    marked_ += objsize(o);
    switch (o->tt) {
      case tt::VSHRSTR:
      case tt::VLNGSTR:
        set2black(o);  // 串无引用，直接黑
        break;
      case tt::VUPVAL:
        // 参考 lgc.c:352：先标它的值，再定色——**开态留灰、闭态转黑**。开态
        // 上值不进灰名单（UpVal 没有 gclist 字段，lobject.h:680），由所属线程
        // 反复遍历。槽值中途变了会不会漏标？不会：开态的槽必在线程栈
        // [0,top) 内，而线程每轮都会被重扫（见 propagate_one 的 VTHREAD 分支）。
        // 所以参考的 remarkupvals 在本侧没有对应物——它补的是"线程已死、上值
        // 还活着"那一格，而线程一死栈就不再变，值在首次标记时已经入账。
        ext_.traverse(*this, o);
        ext_.upval_open(o) ? set2gray(o) : set2black(o);
        break;
      case tt::VUSERDATA: {
        // lgc.c:356-364。**没有 uservalue 的 Udata 不需要变灰**：它唯一的引用是
        // 元表，当场标掉就可以直接黑（这也是它没有 gclist 字段的原因，见
        // obj::Udata）。有 uservalue 的必须入灰——uservalue 是一张 Value 数组，
        // 遍历它要等 propagate，而"先标一半再定色"会漏。
        auto* u = obj::gco2u(o);
        if (u->nuvalue == 0) {
          mark_object(obj::obj2gco(u->metatable));  // markobjectN：可为空
          set2black(o);
          break;
        }
        [[fallthrough]];  // 否则与表同路：入灰名单稍后遍历
      }
      default:
        // 表/闭包/线程/proto/带 uservalue 的 Udata：入灰名单，稍后遍历
        assert(ext_.traverse != nullptr &&
               "M1a: unhandled collectable type in mark");
        link_gray(o);
        break;
    }
  }
  /// getgclist（lgc.c:163）：灰/弱名单的链接字段按类型取。UpVal 没有这个字段
  /// （开态恒灰不入链、闭态恒黑），Udata 的 nuvalue==0 分支也不入链。
  GCObject** gclist_ref(GCObject* o) {
    if (o->tt == tt::VTABLE) return &obj::gco2t(o)->gclist;
    if (o->tt == tt::VUSERDATA) {
      // getgclist:170 的 `lua_assert(u->nuvalue > 0)`。这里到不了 nuvalue==0 的
      // Udata：它恒黑（really_mark 那条分支），而灰名单是唯一调这个函数的地方。
      auto* u = obj::gco2u(o);
      assert(u->nuvalue > 0 && "无 uservalue 的 Udata 不该进灰名单");
      return &u->gclist;
    }
    assert(ext_.gclist != nullptr && "M1a: gclist on unknown collectable type");
    return ext_.gclist(o);
  }
  // linkgclist_（lgc.c:186）：入指定名单并涂灰
  void link_list(GCObject* o, GCObject** list) {
    assert(!isgray(o));  // 不能已在灰名单上
    *gclist_ref(o) = *list;
    *list = o;
    set2gray(o);
  }
  void link_gray(GCObject* o) { link_list(o, &gray_); }

  // ---- 弱表工具（lgc.c iscleared:223 / clearkey:209） ----
  static bool val_is_white(const Value* v) {
    return v->is_collectable() && iswhite(gc_value(v));
  }
  void mark_key(obj::Node* n) {
    GCObject* k = n->key_gc();  // 空槽/死键返回 nullptr：天然豁免
    if (inv_checking_) {
      if (k && iswhite(k)) fail_inv(inv_parent_);
      return;
    }
    if (k && iswhite(k)) really_mark(k);
  }
  /// 能否从弱表清除？null=非回收物不清；串是"值"永不清（顺手标记）；
  /// 其余：未标记者清。
  bool is_cleared(GCObject* o) {
    if (o == nullptr) return false;
    if (tt::novariant(o->tt) == tt::TSTRING) {
      mark_object(o);  // 串是值，永不清除
      return false;
    }
    return iswhite(o);
  }
  /// 空槽的死键：置 DEADKEY 但留槽——移除会断链（lgc.c:201 注释）
  static void clear_key(obj::Node* n) {
    assert(n->value_empty());
    if (n->key.is_collectable()) n->set_key_dead();
  }

  // ---- 传播（lgc.c propagatemark:727 / traversetable:619） ----
  int propagate_one() {
    GCObject* o = gray_;
    nw2black(o);
    gray_ = *gclist_ref(o);  // 出灰名单
    int n;
    if (o->tt == tt::VTABLE) {
      n = traverse_table(obj::gco2t(o));
    } else if (o->tt == tt::VUSERDATA) {
      n = traverse_udata(obj::gco2u(o));
    } else {
      assert(ext_.traverse != nullptr);
      n = static_cast<int>(ext_.traverse(*this, o));
    }
    // 线程**没有屏障**（lgc.c traversethread:688 的注释）：本轮内它的栈还会被
    // mutator 改写，所以每次遍历完都退回 grayagain，让原子阶段再审一遍——
    // 那是此后唯一"mutator 不可能再动它"的时点。分代模式下老线程每轮都要重扫
    // （它可能指向年轻对象）。参考把这段写在 traversethread 里，本侧写在
    // 这里：名单机制归 gc，钩子只管读字段。
    if (o->tt == tt::VTHREAD && (state_ == State::Propagate || isold(o)))
      link_list(o, &grayagain_);
    return n;
  }
  void propagate_all() {
    while (gray_ != nullptr) propagate_one();
  }
  int traverse_table(obj::Table* t) {  // traversetable 分发器
    mark_object(t->metatable ? obj2gco(t->metatable) : nullptr);
    switch (mode_of(t)) {  // **现场读**，与参考同判据（见 mode_of 的注释）
      case 0:  // 强表
        traverse_strong_table(t);
        break;
      case 1:  // 弱值
        traverse_weak_value(t);
        break;
      case 2:  // 弱键（ephemeron）
        traverse_ephemeron(t, false);
        break;
      case 3:  // 全弱：无可传播引用
        if (state_ == State::Propagate)
          link_list(obj2gco(t), &grayagain_);  // 原子阶段重访元表
        else
          link_list(obj2gco(t), &allweak_);    // 稍后清除已死条目
        break;
    }
    return 1 + 2 * static_cast<int>(t->nsize) + static_cast<int>(t->asize);
  }
  /// traverseudata（lgc.c:631）：元表 + 每个 uservalue，然后 `genlink` 按分代
  /// 归位。返回值是"扫描的槽数"（1 + nuvalue），增量步长按它计费——**这个数进
  /// 的是 GC 的工作量节奏，节奏影响回收时机，回收时机是可观测面**，所以不许
  /// 顺手改成 0 或 1。判据：负对照 uservalue-traverse-work（把它摘掉后
  /// `--gc-stress` 档的 weakdiff/vmdiff 必须响）。
  int traverse_udata(obj::Udata* u) {
    mark_object(obj::obj2gco(u->metatable));
    for (std::uint16_t i = 0; i < u->nuvalue; i++) mark_value(&u->uv[i].uv);
    genlink(obj2gco(u));
    return 1 + static_cast<int>(u->nuvalue);
  }
  void traverse_strong_table(obj::Table* t) {
    visit_table_entries(t);
    genlink(obj2gco(t));  // 改名单是副作用，归调用方，不进纯枚举
  }
  /// 强表子对象枚举（traversestrongtable:539）。**标记与不变式自检共用这一条**：
  /// 两处各写一遍必然漂移，而"标记知道、自检不知道"的漂移会让自检恰好漏掉它
  /// 最该抓的东西（漏屏障导致的黑指白）。所以 genlink / link_list 这类改名单的
  /// 动作一律留在调用方，不进这里。
  ///
  /// **空槽的键要清成死键、而且不标**（参考 `if (isempty(gval(n))) clearkey(n)`
  /// 那一句）。这一条不是洁癖：`t[k]=nil` 只把 value 置空、键留槽不断链，若照
  /// 旧写法无条件 `mark_key`，被删掉的键就永远被表钉着——**参考实测会收掉它**
  /// （`t[k]=1; t[k]=nil; k=nil; collectgarbage()` 后 k 的 `__gc` 会跑）。
  /// 更要紧的是加载期锚点表（缺口 ②）就建在这条上：解锚 = `t[obj]=nil`，
  /// 键不清死锚点表就成了只进不出的池子，每个加载过的 proto 永生。
  /// 弱表那两条遍历本来就有这个分支，强表此前漏了。
  void visit_table_entries(obj::Table* t) {
    for (std::uint32_t i = 0; i < t->asize; i++) mark_value(&t->array[i]);
    for (std::uint32_t i = 0; i < t->nsize; i++) {
      obj::Node* n = &t->node[i];
      if (n->value_empty())
        clear_key(n);  // 删除残骸：键转死键，不再钉住对象（不断链）
      else {
        mark_key(n);
        mark_value(&n->value);
      }
    }
  }
  int traverse_array(obj::Table* t) {  // traversearray:514，返回是否新标记
    int marked = 0;
    for (std::uint32_t i = 0; i < t->asize; i++)
      if (GCObject* o = gc_value_n(&t->array[i]); o && iswhite(o)) {
        marked = 1;
        really_mark(o);
      }
    return marked;
  }
  void traverse_weak_value(obj::Table* t) {  // traverseweakvalue:487
    // 数组部分假设有白值（不值得现在遍历确认）——照抄 C 的近似
    bool hasclears = t->asize > 0;
    for (std::uint32_t i = 0; i < t->nsize; i++) {
      obj::Node* n = &t->node[i];
      if (n->value_empty())
        clear_key(n);
      else {
        mark_key(n);  // 键强，照标
        if (!hasclears && is_cleared(n->value_gc())) hasclears = true;
      }
    }
    if (state_ == State::Propagate)
      link_list(obj2gco(t), &grayagain_);  // 原子阶段重访
    else if (hasclears)
      link_list(obj2gco(t), &weak_);  // 稍后清值
    else
      genlink(obj2gco(t));
  }
  int traverse_ephemeron(obj::Table* t, bool inv) {  // traverseephemeron:541
    bool hasclears = false;  // 有白键 → 需清除
    bool hasww = false;      // 有白键→白值条目 → 需再收敛
    int marked = traverse_array(t);
    for (std::uint32_t i = 0; i < t->nsize; i++) {
      // inv 反向遍历加速同表内链式收敛（convergeephemerons 交替方向）
      obj::Node* n = &t->node[inv ? t->nsize - 1 - i : i];
      if (n->value_empty())
        clear_key(n);
      else if (is_cleared(n->key_gc())) {  // 键未标（暂）？
        hasclears = true;
        if (val_is_white(&n->value)) hasww = true;
      } else if (val_is_white(&n->value)) {  // 键已标 → 标值
        marked = 1;
        really_mark(gc_value(&n->value));
      }
    }
    if (state_ == State::Propagate)
      link_list(obj2gco(t), &grayagain_);  // 原子阶段重访
    else if (hasww)
      link_list(obj2gco(t), &ephemeron_);  // 需再传播
    else if (hasclears)
      link_list(obj2gco(t), &allweak_);  // 可能需清白键
    else
      genlink(obj2gco(t));
    return marked;
  }

  // ---- ephemeron 收敛（lgc.c convergeephemerons:755） ----
  void converge_ephemerons() {
    bool changed;
    bool dir = false;
    do {
      GCObject* next = ephemeron_;
      ephemeron_ = nullptr;  // 遍历中可能重新入链
      changed = false;
      while (GCObject* w = next) {
        auto* h = obj::gco2t(w);
        next = h->gclist;  // 链表在循环中重建
        nw2black(h);       // 出链
        if (traverse_ephemeron(h, dir)) {
          propagate_all();  // 传播新标记
          changed = true;   // 所有 ephemeron 需重访
          ++converge_rounds_;  // 测试计量：定点循环确实转了起来
        }
      }
      dir = !dir;
    } while (changed);
  }

  // ---- 原子期清除弱条目（lgc.c clearbykeys:789 / clearbyvalues:812） ----
  void clear_by_keys(GCObject* l) {
    for (; l; l = obj::gco2t(l)->gclist) {
      auto* h = obj::gco2t(l);
      for (std::uint32_t i = 0; i < h->nsize; i++) {
        obj::Node* n = &h->node[i];
        if (is_cleared(n->key_gc())) set_empty(&n->value);  // 键死 → 删条目
        if (n->value_empty()) clear_key(n);
      }
    }
  }
  void clear_by_values(GCObject* l, GCObject* f) {  // 清到 f 为止（复活段）
    for (; l != f; l = obj::gco2t(l)->gclist) {
      auto* h = obj::gco2t(l);
      for (std::uint32_t i = 0; i < h->asize; i++)
        if (is_cleared(gc_value_n(&h->array[i]))) set_empty(&h->array[i]);
      for (std::uint32_t i = 0; i < h->nsize; i++) {
        obj::Node* n = &h->node[i];
        if (is_cleared(n->value_gc())) set_empty(&n->value);
        if (n->value_empty()) clear_key(n);
      }
    }
  }

  /// 锚点表本体（首次用时建）。**建表这一步不许夹在别的分配中间**：
  /// `new_table` 自己就是可失败分配，而它一旦触发紧急回收，此刻正被
  /// `anchor_obj` 保护的那个对象还没进表——所以表必须在装配期
  /// （`Collector::init_anchor_table`）先建好，这里只是兜底。
  obj::Table* anchor_table() {
    if (!is_nil(&anchor_)) return obj::gco2t(gc_value(&anchor_));
    obj::Table* t = new_table(0, 8);
    set_gc(&anchor_, reinterpret_cast<GCObject*>(t));  // 自挂根：见 mark_roots
    return t;
  }

  // ---- 根标记（lgc.c markroots/restartcollection:440） ----
  void mark_roots() {
    if (roots_fn_) roots_fn_(*this);  // VM 侧：线程栈/CI/元表/globals
    mark_value(&registry_);
    mark_value(&anchor_);  // 锚点表：加载期半成品的根（缺口 ②）
    for (Value& v : main_stack_) mark_value(&v);
    for (GCObject* o : extra_roots_) mark_object(o);
    // 上锚途中的临时根（见 anchor_obj；对应参考"先压栈再 luaH_set"）
    for (GCObject* o : temp_anchor_) mark_object(o);
    roots_.for_each_root(
        [this](void* p) { mark_object(static_cast<GCObject*>(p)); });
  }
  void restart_collection() {
    marked_ = 0;
    // cleargraylists（lgc.c:429）：五个名单全清（弱名单残留只活到下次重启）
    gray_ = grayagain_ = weak_ = allweak_ = ephemeron_ = nullptr;
    sweepgc_ = nullptr;
    mark_roots();
    mark_being_fnz();  // 上周期遗留在 tobefnz 的对象必须保活（lgc.c:446）
  }

  // ---- 原子阶段（lgc.c atomic:1543；finalizer 段 M1d 补） ----
  void atomic() {
    state_ = State::Atomic;
    mark_roots();  // registry/栈可能被 API 改动
    propagate_all();
    // remarkupvals（lgc.c:1556）：**死线程**的开态上值。参考的理由是"线程
    // 若被回收，值会赋给上值，但那时屏障已经来不及"；本侧同一格的表现是
    // 老闭包不再被遍历 ⇒ 上值的槽值没人标 ⇒ minor 里被收掉。只处理**白**
    // （本轮已死）的线程：活线程的遍历自己会标。
    if (ext_.mark_upvals != nullptr) {
      for (GCObject* p = allgc_; p != nullptr; p = p->next)
        if (p->tt == tt::VTHREAD && iswhite(p)) ext_.mark_upvals(*this, p);
    }
    propagate_all();
    gray_ = grayagain_;  // 遍历 grayagain（传播期屏障/弱表退回的对象）
    grayagain_ = nullptr;
    propagate_all();
    converge_ephemerons();
    // 此刻所有强可达对象已标记
    clear_by_values(weak_, nullptr);   // 先清弱值（finalizer 前）
    clear_by_values(allweak_, nullptr);
    GCObject* origweak = weak_;
    GCObject* origall = allweak_;
    separate_to_befnz(false);  // 不可达的带终结对象 → tobefnz（本周期不死）
    mark_being_fnz();          // 标记它们（将被终结）
    propagate_all();           // 传播"复活"
    converge_ephemerons();     // 复活再收敛
    clear_by_keys(ephemeron_);  // 从弱表移除已死键
    clear_by_keys(allweak_);
    clear_by_values(weak_, origweak);  // 清复活弱表的值
    clear_by_values(allweak_, origall);
    // （luaS_clearcache：STRCACHE 未移植——纯性能件，见字符串机器注释）
    currentwhite_ = otherwhite();  // 翻白：未标记者变死
    assert(gray_ == nullptr);
  }
  // entersweep（lgc.c:1504）：游标先推进到首个活对象，
  // 避免清扫期新建的对象被跳过
  void entersweep() {
    state_ = State::SweepAllgc;
    assert(sweepgc_ == nullptr);
    sweepgc_ = sweeptolive(&allgc_);
  }

  // ---- 清除（lgc.c sweeplist:892 / freeobj:836） ----
  GCObject** sweep_list(GCObject** p, std::int64_t count) {
    std::uint8_t ow = otherwhite();
    std::uint8_t w = white();
    while (*p != nullptr && count-- > 0) {
      GCObject* curr = *p;
      std::uint8_t m = curr->marked;
      if (m & ow) {  // 死：旧白
        *p = curr->next;
        free_object(curr);
      } else {  // 活：着回当前白，准备下一轮
        curr->marked = (m & ~(color::MASKCOLORS | color::AGEBITS)) | w;
        p = &curr->next;
      }
    }
    return *p == nullptr ? nullptr : p;
  }
  void free_object(GCObject* o) {
    finalizers_.erase(o);  // 终结回调不随对象陪葬（RAII map）
    switch (o->tt) {
      case tt::VTABLE: {
        auto* t = obj::gco2t(o);
        if (t->array) reallocate(t->array, t->asize * sizeof(Value), 0);
        if (t->node) reallocate(t->node, t->nsize * sizeof(obj::Node), 0);
        break;
      }
      case tt::VSHRSTR: {
        auto* ts = obj::gco2ts(o);
        remove_from_strt(ts);  // luaS_remove：strt 是索引非根集，free 时摘链
        reallocate(o, obj::size_strshr(ts->len()), 0);
        return;
      }
      case tt::VLNGSTR: {
        auto* ts = obj::gco2ts(o);
        // 数据头后内联（LSTRREG），单块释放；外部串（LSTRMEM）经 falloc，M6
        reallocate(o, obj::size_strlng(ts->u.lnglen), 0);
        return;
      }
      case tt::VUSERDATA: {
        // freeobj:861。payload 与 uservalue 数组都在同一块里（getudatamem 是头后
        // 内联），所以**一次释放**——谁要是在这里再 reallocate 一次 payload，
        // 就是在 free 别人拥有的内存，而判据是 asan 不是值比对（AGENTS §4.2）。
        auto* u = obj::gco2u(o);
        reallocate(o, obj::sizeudata(u->nuvalue, u->len), 0);
        return;
      }
      default:
        // 外部可回收类型（闭包/上值/线程/proto）：由 lua.state 负责析构与
        // 释放自持子块（含对象本体），见 Ext::destroy
        if (ext_.destroy != nullptr) {
          ext_.destroy(*this, o);
          return;
        }
        break;
    }
    reallocate(o, sizeof(obj::Table), 0);  // 表头尺寸上界
  }

  // luaC_freeallobjects（lgc.c:1524）：关闭路径——先跑完全部终结器再释放
  void free_all() {
    closing_ = true;               // GCSTPCLS：此后不再接受新终结器
    if (kind_ != Kind::Inc) minor2inc(Kind::Inc);
    separate_to_befnz(true);       // 全部带终结对象迁往 tobefnz
    assert(finobj_ == nullptr);
    call_all_pending_finalizers();  // mock 回调；复活对象回 allgc 一并释放
    assert(finobj_ == nullptr);
    for (GCObject** list : {&allgc_, &finobj_, &tobefnz_}) {
      GCObject* o = *list;
      while (o) {
        GCObject* next = o->next;
        free_object(o);
        o = next;
      }
      *list = nullptr;
    }
  }

  // ---- debt（lstate.c luaE_setdebt / lgc.c setpause） ----
  std::int64_t gettotalbytes() const { return totalbytes_ - debt_; }
  void set_debt(std::int64_t d) {
    std::int64_t tb = gettotalbytes();
    totalbytes_ = tb + d;
    debt_ = d;
  }
  void set_pause_debt() {
    std::int64_t threshold = marked_ * gcpause_ / 100;
    std::int64_t d = threshold - gettotalbytes();
    if (d < 0) d = 0;
    set_debt(d);
  }
  // setminordebt（lgc.c:1509）：下次 minor 收集在"老字节增长 genminormul%"
  // 后触发（线性近似，luaO_applyparam 非线性编码留待参数调优里程碑）
  void set_minor_debt() {
    set_debt(GCmajorminor_ * genminormul_ / 100);
  }

  // incstep（lgc.c:1710）：做够工作单元为止
  void inc_step() {
    std::int64_t work2do =
        static_cast<std::int64_t>(stepmul_) / 100 * (stepsize_ / 8);
    bool fast = (work2do == 0);  // 特例：快进做完整收集
    int r;
    do {
      r = single_step(fast);
      if (r == Step2Minor) return;  // 转回 minor，收束
      if (r == Step2Pause || (r == AtomicStep && !fast)) break;
      work2do -= r;
    } while (fast || work2do > 0);
    if (state_ == State::Pause) set_pause_debt();
    else set_debt(stepsize_);
  }

  // sweepstep（lgc.c:1588）：当前列表扫完才推进到下一状态
  void sweep_step(State next, GCObject** nextlist, bool fast) {
    if (sweepgc_ != nullptr)
      sweepgc_ = sweep_list(sweepgc_, fast ? INT64_MAX : GCSWEEPMAX);
    else {
      state_ = next;
      sweepgc_ = nextlist;
    }
  }

  // sweeptolive（lgc.c:915）：把游标推进到下一个活对象（或表尾）
  GCObject** sweeptolive(GCObject** p) {
    GCObject** old = p;
    do {
      p = sweep_list(p, 1);
    } while (p == old);
    return p;
  }

  // fullinc（lgc.c:1770）
  void full_inc() {
    if (keepinvariant(state_)) entersweep();  // 把黑全刷回白
    run_until(State::Pause);                  // 完成进行中的 sweep
    run_until(State::CallFin);                // 跑到终结器阶段
    run_until(State::Pause);                  // 跑完终结器
    set_pause_debt();
  }

  // ---------- 分代：minor 收集（lgc.c youngcollection:1330） ----------
  void young_collection() {
    std::int64_t addedold1 = 0;
    std::int64_t saved = marked_;  // atomic 会污染 marked_，保护之
    assert(state_ == State::Propagate);
    if (firstold1_ != nullptr) {  // 常规 OLD1 对象？
      mark_old(firstold1_, reallyold_);  // 它们现在真老了
      firstold1_ = nullptr;
    }
    mark_old(finobj_, finobjrold_);
    mark_old(tobefnz_, nullptr);
    atomic();  // 全根重标（会丢 marked_ 语义，下面恢复）
    // 扫育儿室并拿到 survival 段尾指针
    state_ = State::SweepAllgc;
    GCObject** psurvival =
        sweep_gen(&allgc_, survival_, &firstold1_, &addedold1);
    sweep_gen(psurvival, old1_, &firstold1_, &addedold1);  // 扫 survival 段
    reallyold_ = old1_;
    old1_ = *psurvival;   // survival 的幸存者变 OLD1
    survival_ = allgc_;   // 所有 NEW 变 survival
    GCObject* dummy = nullptr;  // finobj 链不做 firstold1 优化
    psurvival = sweep_gen(&finobj_, finobjsur_, &dummy, &addedold1);
    sweep_gen(psurvival, finobjold1_, &dummy, &addedold1);
    finobjrold_ = finobjold1_;
    finobjold1_ = *psurvival;
    finobjsur_ = finobj_;
    sweep_gen(&tobefnz_, nullptr, &dummy, &addedold1);
    marked_ = saved + addedold1;  // 累计"变老字节"
    if (checkminormajor()) {      // 变老太多 → 转 major（增量）模式
      minor2inc(Kind::GenMajor);
      marked_ = 0;  // 首个 major 周期不设暂停（setpause 语义）
    } else {
      finishgencycle();
    }
  }

  // sweepgen（lgc.c:1253）：minor 清扫——死物释放，活物推进年龄
  GCObject** sweep_gen(GCObject** p, GCObject* limit, GCObject** pfirstold1,
                       std::int64_t* paddedold) {
    static const std::uint8_t nextage[] = {
        G_SURVIVAL,  // from G_NEW（下面单独处理）
        G_OLD1,      // from G_SURVIVAL
        G_OLD1,      // from G_OLD0
        G_OLD,       // from G_OLD1
        G_OLD,       // from G_OLD（不变）
        G_TOUCHED1,  // from G_TOUCHED1（不变，correctgraylist 处理）
        G_TOUCHED2,  // from G_TOUCHED2（同上）
    };
    std::int64_t addedold = 0;
    std::uint8_t w = white();
    GCObject* curr;
    while ((curr = *p) != limit) {
      if (iswhite(curr)) {  // 死（minor 非增量，白即死）
        assert(!isold(curr));
        *p = curr->next;
        free_object(curr);
      } else {
        std::uint8_t a = getage(curr);
        if (a == G_NEW) {  // 新对象回白，年龄进 survival
          curr->marked = (curr->marked & ~(color::MASKCOLORS | color::AGEBITS)) |
                         w | G_SURVIVAL;
        } else {  // 其余变老，保持颜色
          assert(a != G_OLD1);  // 已在 markold 推进
          setage(curr, nextage[a]);
          if (getage(curr) == G_OLD1) {
            addedold += objsize(curr);
            if (*pfirstold1 == nullptr) *pfirstold1 = curr;
          }
        }
        p = &curr->next;
      }
    }
    *paddedold += addedold;
    return p;
  }

  // markold（lgc.c:1281）：minor 收集开始时，OLD1 黑对象要重扫一轮
  void mark_old(GCObject* from, GCObject* to) {
    for (GCObject* p = from; p != to; p = p->next) {
      if (getage(p) == G_OLD1) {
        assert(!iswhite(p));
        setage(p, G_OLD);  // 现在它们真老了
        if (isblack(p)) really_mark(p);  // 重进灰名单
      }
    }
  }

  // correctgraylist（lgc.c:1224）：minor 收集后修灰名单
  //
  // 三条分支的顺序照抄参考：**白 → 出链**；**TOUCHED1 → 转黑留在链上等下轮**；
  // **线程 → 非白就留在链上**（参考 `else if (curr->tt == LUA_VTHREAD) goto
  // remain`）。最后一条本侧漏过：漏了就把线程涂黑并摘出灰名单，和 sweep2old
  // 那个漏的是同一类错——线程一旦被"当成普通对象处理"，它的栈就不再是根。
  // 其余（真老对象）转黑出链；TOUCHED2 先退回 OLD。
  GCObject** correct_graylist(GCObject** p) {
    GCObject* curr;
    while ((curr = *p) != nullptr) {
      GCObject** next = gclist_ref(curr);
      if (iswhite(curr)) {  // 清扫期变白 → 出链
        *p = *next;
        continue;
      }
      if (getage(curr) == G_TOUCHED1) {  // 本周期被触碰？
        nw2black(curr);           // 涂黑，供下个周期屏障
        setage(curr, G_TOUCHED2);
        p = next;  // 留在链上
        continue;
      }
      if (curr->tt == tt::VTHREAD) {  // 线程留在链上，下轮继续看
        p = next;
        continue;
      }
      if (getage(curr) == G_TOUCHED2) setage(curr, G_OLD);
      nw2black(curr);  // 出链并涂黑
      *p = *next;
    }
    return p;
  }
  // correctgraylists（lgc.c:1260）：全部灰链并入 grayagain 后修正
  void correct_graylists() {
    GCObject** list = correct_graylist(&grayagain_);
    *list = weak_;
    weak_ = nullptr;
    list = correct_graylist(list);
    *list = allweak_;
    allweak_ = nullptr;
    list = correct_graylist(list);
    *list = ephemeron_;
    ephemeron_ = nullptr;
    correct_graylist(list);
  }

  // finishgencycle（lgc.c:1300）
  void finishgencycle() {
    correct_graylists();
    check_sizes();  // 参考这里有 checkSizes（串表稀疏则减半），本侧此前漏了
    state_ = State::Propagate;  // 跳过 restart，minor 常驻 Propagate
    if (tobefnz_ != nullptr && !emergency_)
      call_all_pending_finalizers();  // minor 模式一次跑完终结器
  }

  // checkminormajor（lgc.c:1399）：变老字节超 majormajor% 存活集 → 转 major
  bool checkminormajor() {
    std::int64_t limit = GCmajorminor_ * minormajor_ / 100;
    if (limit == 0) return false;  // 特例：0 表示永不做 major
    return marked_ >= limit;
  }

  // checkmajorminor（lgc.c:1470）：major 原子后能否回 minor
  bool checkmajorminor() {
    if (kind_ == Kind::GenMajor) {
      std::int64_t numbytes = gettotalbytes();
      std::int64_t addedbytes = numbytes - GCmajorminor_;
      std::int64_t limit = addedbytes * majorminor_ / 100;
      std::int64_t tobecollected = numbytes - marked_;
      if (tobecollected > limit) {
        atomic2_gen();  // 回分代模式
        set_minor_debt();
        return true;  // 退出增量收集
      }
    }
    GCmajorminor_ = marked_;  // 记下本轮存活字节，备下轮比较
    return false;
  }

  // sweep2old（lgc.c:1132）：进分代时全刷成老
  //
  // **本侧从 M5b-2a 起这里一直是错的**，注释还写着"无串/线程/开upval，全黑"
  // ——那是 M1c 只有表和串时的老实话。协程与上值挂上 allgc 之后它就成了假话：
  // 把线程涂黑意味着 `traversethread` 永远不会再跑，**主栈从此不是根**，
  // 只被局部变量引用的对象在下一次 minor 就被收掉。
  // 实测形状：`collectgarbage("generational")` 之后 `local keep = {}` 循环里
  // 往里塞东西，再 collectgarbage —— keep 直接没了（asan 指到读已释放 Table）。
  // 参考那两条分支一条都不能省：线程要"被反复看"，开态上值恒灰。
  void sweep2old(GCObject** p) {
    while (GCObject* curr = *p) {
      if (iswhite(curr)) {
        *p = curr->next;
        free_object(curr);
      } else {
        setage(curr, G_OLD);
        if (curr->tt == tt::VTHREAD) {
          // 线程必须被看着：linkgclist(th, grayagain)（lgc.c:1147-1150）
          link_list(curr, &grayagain_);
        } else if (curr->tt == tt::VUPVAL && ext_.upval_open(curr)) {
          set2gray(curr);  // 开态上值恒灰（它没有 gclist，靠所属线程遍历）
        } else {
          nw2black(curr);
        }
        p = &curr->next;
      }
    }
  }

  // atomic2gen（lgc.c:1389）：增量原子周期后切入分代布局
  void atomic2_gen() {
    gray_ = grayagain_ = weak_ = allweak_ = ephemeron_ = nullptr;
    state_ = State::SweepAllgc;
    sweep2old(&allgc_);
    reallyold_ = old1_ = survival_ = allgc_;  // 活物全老
    firstold1_ = nullptr;
    sweep2old(&finobj_);
    finobjrold_ = finobjold1_ = finobjsur_ = finobj_;
    sweep2old(&tobefnz_);
    kind_ = Kind::GenMinor;
    GCmajorminor_ = marked_;  // 老字节基线
    marked_ = 0;              // 改计"新增老字节"
    finishgencycle();
  }

  // entergen（lgc.c:1425）
  void enter_gen() {
    run_until(State::Pause);      // 收尾进行中的周期
    run_until(State::Propagate);  // 起新周期
    atomic();                     // 全标一轮，保证标记正确+弱表已清
    atomic2_gen();
    set_minor_debt();
  }

  // minor2inc（lgc.c:1307）：退回增量模式（进"扫全部"态清一清黑）
  void minor2inc(Kind k) {
    GCmajorminor_ = marked_;
    kind_ = k;
    reallyold_ = old1_ = survival_ = nullptr;
    finobjrold_ = finobjold1_ = finobjsur_ = nullptr;
    entersweep();
    set_debt(stepsize_);
  }

  // fullgen（lgc.c:1457）：分代模式下的 full_gc
  void full_gen() {
    minor2inc(Kind::Inc);
    enter_gen();
  }

  // ---------- 终结器队列（lgc.c 流转全真，仅 GCTM 的脚本调用桩化） ----------
  static GCObject** findlast(GCObject** p) {
    while (*p != nullptr) p = &(*p)->next;
    return p;
  }
  static bool tofinalize(GCObject* o) { return o->marked & color::FINALIZED; }

  // udata2finalize + GCTM 的 mock 版：回链 allgc、清 FINALIZEDBIT、调回调
  void finalize_one() {
    GCObject* o = tobefnz_;
    assert(tobefnz_ != nullptr && tofinalize(o));
    tobefnz_ = o->next;             // 出 tobefnz
    o->next = allgc_;               // 回 allgc
    allgc_ = o;
    o->marked &= ~color::FINALIZED;  // 恢复"正常"
    if (issweepphase(state_))
      makewhite(o);  // "扫掉"它（本周期不再管）
    else if (getage(o) == G_OLD1)
      firstold1_ = o;  // 它是链上首个 OLD1
    auto it = finalizers_.find(o);
    if (it != finalizers_.end()) {  // mock：native 回调代替 __gc 闭包（单测路径）
      Finalizer fn = std::move(it->second);
      finalizers_.erase(it);
      fn(*this, o);  // 回调可 add_root 复活 o
    } else if (callgc_fn_ != nullptr) {
      // 参考 GCTM：查 __gc、有就保护着调（0 结果、不许 yield、报错只警告）。
      // **顺序要紧**：链表手术已经把它放回 allgc 并翻白了，此刻起它是
      // "可复活"的——钩子里那次调用把它压在栈上（栈是根），所以
      // `__gc` 里再存回全局表就能活过这一轮。
      callgc_fn_(*this, o);
    }
  }
  void call_all_pending_finalizers() {
    while (tobefnz_ != nullptr) finalize_one();
  }

  // separatetobefnz（lgc.c:1010）：finobj 中不可达者迁往 tobefnz
  void separate_to_befnz(bool all) {
    GCObject** p = &finobj_;
    GCObject** lastnext = findlast(&tobefnz_);
    GCObject* curr;
    while ((curr = *p) != finobjold1_) {  // finobjold1 后不可能白
      assert(tofinalize(curr));
      if (!(iswhite(curr) || all)) {
        p = &curr->next;  // 可达，跳过
      } else {
        if (curr == finobjsur_) finobjsur_ = curr->next;
        *p = curr->next;              // 出 finobj
        curr->next = *lastnext;       // 接 tobefnz 尾
        *lastnext = curr;
        lastnext = &curr->next;
      }
    }
  }
  // markbeingfnz（lgc.c:388）：待终结对象本周期不死
  void mark_being_fnz() {
    for (GCObject* o = tobefnz_; o != nullptr; o = o->next) mark_object(o);
  }
  // checkpointer/correctpointers（lgc.c:1039/1052）
  void checkpointer(GCObject** p, GCObject* o) {
    if (o == *p) *p = o->next;
  }
  void correctpointers(GCObject* o) {
    checkpointer(&survival_, o);
    checkpointer(&old1_, o);
    checkpointer(&reallyold_, o);
    checkpointer(&firstold1_, o);
  }

  // ---- 屏障实现（lgc.c luaC_barrier_:246 / luaC_barrierback_:268） ----
  void barrier_forward(GCObject* o, GCObject* v) {
    if (keepinvariant(state_)) {
      really_mark(v);  // 恢复不变式
      if (isold(o)) {
        assert(!isold(v));  // 白对象不可能已是老的
        setage(v, G_OLD0);  // 跨代前向屏障：v 记 OLD0（不能直接 OLD，
      }                     // 它可能还指着年轻对象）
    } else if (issweepphase(state_)) {
      if (kind_ != Kind::GenMinor)
        makewhite(o);  // 增量清除期：着白避免重复屏障
                       // （分代 minor 的 sweep 不区分白与死，不能做）
    }
  }
  void barrier_back_(GCObject* o) {
    assert(isblack(o));
    if (getage(o) == G_TOUCHED2)  // 已在灰名单上？
      set2gray(o);                // 退回灰以变 touched1
    else                          // 链入 grayagain 并涂灰
      link_list(o, &grayagain_);
    if (isold(o)) setage(o, G_TOUCHED1);  // 本周期被触碰
  }

  // genlink（lgc.c:470）：TOUCHED1 回 grayagain 等 correctgraylist；
  // TOUCHED2 不需回链，但必须转回 OLD。增量模式下恒空操作。
  void genlink(GCObject* o) {
    assert(isblack(o));
    if (getage(o) == G_TOUCHED1)
      link_list(o, &grayagain_);
    else if (getage(o) == G_TOUCHED2)
      setage(o, G_OLD);
  }

  /// 记一笔违规，**不 abort**（理由见 check_invariant 的注释：-DNDEBUG 下
  /// assert 会被编掉，那张网等于不存在）。父对象类型留着，报警时打出来——
  /// "哪个类型漏了屏障"正是这张网要回答的问题。
  void fail_inv(const GCObject* parent) const {
    ++inv_violations_;
    if (inv_violations_ == 1)
      inv_first_bad_ = parent != nullptr ? static_cast<int>(parent->tt) : -1;
  }

  /// 报警并停：语料/asan 战役用的入口（vmdriver `--inv-check`）。
  [[noreturn]] void inv_abort() const {
    static constexpr char kHex[] = "0123456789abcdef";
    std::fputs("tri-color invariant violated: black -> white, parent tt=", stderr);
    const int t = inv_first_bad_ >= 0 ? inv_first_bad_ : 255;
    if (t >= 16) std::fputc(kHex[t / 16], stderr);
    std::fputc(kHex[t % 16], stderr);
    std::fputs("\n（--inv-check 的三色不变式自检；父对象类型见上，"
               "多半是往黑对象里写了白指针而漏了写屏障）\n", stderr);
    std::abort();
  }

  static void* default_realloc(void* p, std::size_t, std::size_t n) {
    return n == 0 ? (std::free(p), nullptr) : std::realloc(p, n);
  }

  ReallocFn realloc_fn_;
  RootTable& roots_;
  friend class Emergency_roots;  // 抬根钩子的存取（见类外定义）
  Ext ext_;                    // 外部可回收类型的字段访问器（装配期注入）
  void* ctx_ = nullptr;  // 所属 VM；钩子里 static_cast 回去
  void (*roots_fn_)(Collector&) = nullptr;  // 线程栈/元表等 VM 侧根
  void (*callgc_fn_)(Collector&, GCObject*) = nullptr;  // __gc 调用（GCTM）
  void (*checkfinalizer_fn_)(Collector&, GCObject*, obj::Table*) = nullptr;
  int (*emergency_enter_)(Collector&) = nullptr;  // 紧急回收抬根（Emergency_roots）
  void (*emergency_leave_)(Collector&, int) = nullptr;
  // 链表
  GCObject* allgc_ = nullptr;
  GCObject* gray_ = nullptr;
  GCObject* grayagain_ = nullptr;
  GCObject* weak_ = nullptr;      // 弱值表（atomic 清值）
  GCObject* allweak_ = nullptr;   // 全弱表（清键清值）
  GCObject* ephemeron_ = nullptr; // 弱键表（收敛）
  // 终结与分代链（lgc.c 注释 28-46 的全套）
  GCObject* finobj_ = nullptr;     // 带终结器对象
  GCObject* tobefnz_ = nullptr;    // 待终结
  GCObject* finobjsur_ = nullptr;  // finobj 的 survival 段
  GCObject* finobjold1_ = nullptr;
  GCObject* finobjrold_ = nullptr;
  GCObject* survival_ = nullptr;   // allgc 的 survival 段头
  GCObject* old1_ = nullptr;
  GCObject* reallyold_ = nullptr;
  GCObject* firstold1_ = nullptr;  // allgc 中首个 OLD1（markold 优化）
  GCObject** sweepgc_ = nullptr;  // 增量 sweep 游标（lgc.c sweepgc）
  // 记账（lstate.h）
  std::int64_t totalbytes_ = 4096;
  std::int64_t debt_ = 0;
  std::int64_t marked_ = 0;
  std::int64_t GCmajorminor_ = 0;  // 上轮 major 存活字节（分代基线）
  int gcpause_ = 250;      // LUAI_GCPAUSE
  int stepmul_ = 200;      // LUAI_GCMUL
  int stepsize_ = 200 * 64;  // LUAI_GCSTEPSIZE（按 Table 尺寸近似）
  int minormajor_ = 70;    // LUAI_MINORMAJOR
  int majorminor_ = 50;    // LUAI_MAJORMINOR
  int genminormul_ = 20;   // LUAI_GENMINORMUL
  // 状态
  std::uint8_t currentwhite_ = color::WHITE0;
  State state_ = State::Pause;
  Kind kind_ = Kind::Inc;
  bool stopped_ = false;
  bool internal_stop_ = false;  // 参考 gcstp 的 GCSTPGC 位
  bool stress_ = false;   // 安全点强制推进（M5b-2a 验收 + 官方 tracegc 的替身）
  bool load_stress_ = false;  // 加载期安全点强制推进（缺口 ② 的负对照机关）
  bool anchor_built_ = false;  // 锚点表已在装配期建好
  bool inv_check_ = false;  // 三色不变式自检（vmdriver --inv-check）
  /// 循环头的派生位：`(stress_ || inv_check_) && !stopped_`。见 `urgent()`
  /// 的注释 —— **只许由 `refresh_urgent_()` 写**，不许直接赋值。
  bool urgent_ = false;
  /// 默认值照 lstate.c:380-385（LUAI_GCPAUSE/GCMUL/GCSTEPSIZE/GENMINORMUL/
  /// MINORMAJOR/MAJORMINOR），实测读回 20/50/68/250/200/9600
  Value memerrmsg_{};       // init_memerrmsg 填；见 raise_oom 注释
  bool has_memerrmsg_ = false;
  Value errerrmsg_{};       // init_errerrmsg 填；见 errerr 注释（零分配要求）
  bool has_errerrmsg_ = false;
  std::uint8_t gcparams_[6] = {  // 6 == LUA_GCPN
      code_param(20), code_param(50), code_param(68),
      code_param(250), code_param(200), code_param(9600)};
  mutable std::size_t inv_violations_ = 0;  // 本轮 check_invariant 数到的违规
  mutable int inv_first_bad_ = -1;          // 首个违规的父对象 tt
  unsigned inv_tick_ = 0;   // 安全点计数，用于按步长摊薄 O(allgc) 的自检
  unsigned inv_check_stride_ = 1;
  bool emergency_ = false;  // gcemergency：跳过终结器与收缩
  bool closing_ = false;    // GCSTPCLS
  std::size_t oom_count_ = 0;  // 本进程报过几次 OOM（含被 pcall/resume 吞掉的）
  std::size_t retry_count_ = 0;  // 其中多少次被紧急回收救回
  /// 堆上限（字节）。0 = 不设限。**宿主策略，不是 VM 知识**：引擎档默认关，
  /// 外部用户脚本档由宿主设一个。
  std::size_t limit_ = 0;
  std::size_t converge_rounds_ = 0;  // 测试计量：ephemeron 收敛轮数
  // 根
  Value registry_{};
  Value anchor_{};  // 锚点表（加载期半成品的根，见 anchor_obj）
  std::vector<Value> main_stack_;
  std::vector<GCObject*> extra_roots_;
  std::vector<GCObject*> temp_anchor_;  // 上锚途中（anchor_obj 内）的临时根
  std::unordered_map<GCObject*, Finalizer> finalizers_;  // mock __gc 回调
  // 串表（lstate.h stringtable）：interning 索引，桶链走 u.hnext；
  // 宿主分配器（同灰名单纪律——非 GC 对象）。C 的 nuse==INT_MAX→fullgc
  // 保险丝在 size_t 计数下不可达，未移植。
  static constexpr std::size_t MINSTRTABSIZE = 128;  // lstring.c:37
  static constexpr std::size_t MAXSTRTB = 1u << 29;  // luaM_limitN 近似
  static constexpr std::size_t MAXSHORTLEN = 40;     // LUAI_MAXSHORTLEN
  std::vector<obj::TString*> strt_{MINSTRTABSIZE, nullptr};
  std::size_t strt_nuse_ = 0;
  // ---- GC 参数（lstate.c:380-385 + lobject.c:62/89）----
  /// GC 参数存成 8 位"5 位尾数 + 4 位指数（excess-7）"的**浮点式量化编码**
  /// （`lu_byte gcparams[LUA_GCPN]`）。所以 `collectgarbage("param", n)` 读回
  /// 的是量化后的值，**不是**写进去的那个：实测 33→32、77→75。这个量化是
  /// 可观测规格，逐位照抄，不许"存原值返回原值"图省事。
  /// 索引序 = LUA_GCP*：minormul, majorminor, minormajor, pause, stepmul, stepsize
  static constexpr int kGcpMinormul = 0, kGcpMajorminor = 1, kGcpMinormajor = 2,
                       kGcpPause = 3, kGcpStepmul = 4, kGcpStepsize = 5;
  static constexpr std::int64_t kMaxLmem =
      std::numeric_limits<std::int64_t>::max();

 public:  // code_param/apply_param 是纯函数，开放给单测钉量化表
  /// luaO_ceillog2：最小的 e 使 x <= 2^e
  static unsigned ceil_log2(unsigned x) {
    unsigned e = 0;
    while ((1ULL << e) < x && e < 32) e++;
    return e;
  }

  static std::uint8_t code_param(unsigned p) {
    if (p >= (static_cast<std::int64_t>(0x1F) << (0xF - 7 - 1)) * 100)
      return 0xFF;  // 溢出 → 编码上限
    const std::uint32_t q = (static_cast<std::uint32_t>(p) * 128 + 99) / 100;
    if (q < 0x10) return static_cast<std::uint8_t>(q);  // 次正规
    const unsigned log = ceil_log2(q + 1) - 5u;
    return static_cast<std::uint8_t>(((q >> log) - 0x10) | ((log + 1) << 4));
  }

  static std::int64_t apply_param(std::uint8_t p, std::int64_t x) {
    int m = p & 0xF;  // 尾数
    int e = p >> 4;   // 指数
    if (e > 0) {
      e--;        // 正规数：指数偏 1
      m += 0x10;  // 尾数补隐含位（上限 0x1F）
    }
    e -= 7;  // excess-7
    if (e >= 0) {
      if (x < (kMaxLmem / 0x1F) >> e) return (x * m) << e;
      return kMaxLmem;
    }
    e = -e;
    if (x < kMaxLmem / 0x1F) return (x * m) >> e;  // 先乘精度更高
    if ((x >> e) < kMaxLmem / 0x1F) return (x >> e) * m;
    return kMaxLmem;
  }

 public:
  /// collectgarbage("param", n[, v])：返回**旧值**；v < 0（含缺席时
  /// luaL_optinteger 给的 -1）只读不写——这条不是我们宽厚，是 lapi.c:1240 的
  /// `if (value >= 0)`。
  std::int64_t set_gc_param(int which, std::int64_t value) {
    const std::int64_t old = apply_param(gcparams_[which], 100);
    if (value >= 0)
      gcparams_[which] = code_param(static_cast<unsigned>(value));
    return old;
  }

 private:
  /// 不变式自检模式：为真时 mark_object/mark_value/mark_key 从"标黑"变成
  /// "断言非白"。这样标记与自检共用同一条子对象枚举（缺口 ⑤ 的设计要点）。
  /// 用 mutable 之外的写法是因为 check_invariant 需要调 ext_.traverse，而那个
  /// 钩子的签名是 Collector&（它要能标黑）。
  bool inv_checking_ = false;
  const GCObject* inv_parent_ = nullptr;
  std::uint32_t seed_;
};

// ---------- 紧急回收抬根（声明见类前注释） ----------
inline Emergency_roots::Emergency_roots(Collector& c) : c_(&c), saved_(-1) {
  if (c.emergency_enter_ != nullptr) saved_ = c.emergency_enter_(c);
}
inline Emergency_roots::~Emergency_roots() {
  // 析构器必须 noexcept 且**一定**跑到：`full_gc` 里再失败会 raise_oom 抛
  // Raise（宪法 4），展开穿过这里——所以还原动作不能写在调用点后面。
  if (saved_ >= 0) c_->emergency_leave_(*c_, saved_);
}

}  // namespace lua::gc

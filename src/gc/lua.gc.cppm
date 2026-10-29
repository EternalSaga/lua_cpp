module;
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string_view>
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
  Pause, Propagate, EnterAtomic, Atomic, SweepAllgc, SweepEnd
};
inline bool keepinvariant(State s) { return s <= State::Atomic; }
inline bool issweepphase(State s) { return s >= State::SweepAllgc; }

// singlestep 的返回值（lgc.c step2pause/atomicstep）
enum StepResult : int { Normal = 0, Step2Pause, AtomicStep };

// 分配器：nsize==0 表示释放；失败返回 nullptr（可注入失败，M1 退出标准）
using ReallocFn =
    std::function<void*(void* ptr, std::size_t osize, std::size_t nsize)>;

class Collector {
 public:
  explicit Collector(RootTable& roots) : roots_(roots) { set_nil(&registry_); }
  ~Collector() { free_all(); }
  Collector(const Collector&) = delete;

  // 默认 malloc 分配器；测试可替换以注入失败
  void set_allocator(ReallocFn f) { realloc_fn_ = std::move(f); }

  // ---------- 分配（lmem.c luaM_realloc_ + lgc.c luaC_newobj） ----------
  void* reallocate(void* ptr, std::size_t osize, std::size_t nsize) {
    void* np = realloc_fn_ ? realloc_fn_(ptr, osize, nsize)
                           : default_realloc(ptr, osize, nsize);
    if (nsize > 0 && np == nullptr) raise_oom();  // 宪法 4：抛 Raise
    debt_ -= static_cast<std::int64_t>(nsize) -
             static_cast<std::int64_t>(osize);  // lmem.c:187
    return np;
  }

  GCObject* new_object(std::uint8_t type_tag, std::size_t size) {
    void* p = reallocate(nullptr, 0, size);
    auto* o = static_cast<GCObject*>(p);
    o->next = allgc_;
    o->tt = type_tag;
    o->marked = white();  // luaC_newobj:297 新对象着当前白
    allgc_ = o;
    return o;
  }

  obj::Table* new_table(std::uint32_t asize = 0) {
    auto* t = static_cast<obj::Table*>(
        new_object(tt::VTABLE, sizeof(obj::Table)));
    // 忠实 luaH_new（ltable.c）：入链后先全部空初始化，再做可抛分配——
    // 构造中途抛 Raise 时对象可被 GC 安全遍历/回收（宪法 4 健全性前提）。
    t->metatable = nullptr;
    t->gclist = nullptr;
    t->array = nullptr;
    t->asize = 0;
    t->node = nullptr;
    t->nsize = 0;
    if (asize) {
      auto* a = static_cast<Value*>(reallocate(nullptr, 0, asize * sizeof(Value)));
      for (std::uint32_t i = 0; i < asize; i++) set_nil(&a[i]);
      t->array = a;
      t->asize = asize;
    }
    check_gc();
    return t;
  }

  obj::TString* new_string(std::string_view s) {
    auto* ts = static_cast<obj::TString*>(
        new_object(tt::VSHRSTR, obj::size_strshr(s.size())));
    ts->hash = 0;  // 裸分配不走成员初始化器，字段必须显式初始化
    ts->len = static_cast<std::uint32_t>(s.size());
    std::memcpy(ts->data(), s.data(), s.size());
    ts->data()[s.size()] = '\0';
    check_gc();
    return ts;
  }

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

  // 数组槽写入（0-based）+ 前向屏障
  void set_array(obj::Table* t, std::uint32_t i, const Value& v) {
    assert(i < t->asize);
    t->array[i] = v;
    barrier(obj2gco(t), &t->array[i]);
  }

  // ---------- 根 ----------
  Value& registry() { return registry_; }
  std::vector<Value>& main_stack() { return main_stack_; }
  void add_root(GCObject* o) { extra_roots_.push_back(o); }
  void clear_extra_roots() { extra_roots_.clear(); }

  // ---------- GC 驱动 ----------
  void check_gc() {  // luaC_condGC
    if (stopped_) return;
    if (debt_ <= 0) step();
  }
  void stop(bool s = true) { stopped_ = s; }
  bool stopped() const { return stopped_; }
  void set_pause(int percent) { gcpause_ = percent; }
  State state() const { return state_; }

  // 一步增量（incstep 的简化：做一份工作后按状态设 debt/pause）
  void step() {
    if (stopped_) return;
    int work = 200;  // 工作预算（STEPMUL 简化）
    do {
      work -= single_step();
    } while (work > 0 && state_ != State::Pause);
    if (state_ == State::Pause) set_pause_debt();
  }

  // 状态机单步（lgc.c singlestep:1617，去掉分代/弱表分支）
  int single_step() {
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
        entersweep();
        return AtomicStep;
      case State::Atomic:  // atomic() 已推进到 sweep
        entersweep();
        return AtomicStep;
      case State::SweepAllgc:
        if (sweepgc_ == nullptr) sweepgc_ = &allgc_;
        sweepgc_ = sweep_list(sweepgc_, GCSWEEPMAX);  // lgc.c sweepstep
        if (sweepgc_ == nullptr) state_ = State::SweepEnd;
        return GCSWEEPMAX;
      case State::SweepEnd:
        state_ = State::Pause;
        return Step2Pause;
    }
    return 1;
  }

  // 完整一轮（luaC_fullgc）：标记到不动点 + 清除全部。
  // M1a 简化：从 Pause 态调用（中途调用会过保留活集，测试保证调用点）。
  void full_gc() {
    restart_collection();
    while (gray_ != nullptr) propagate_one();
    atomic();
    GCObject** p = &allgc_;
    while (p != nullptr) p = sweep_list(p, INT64_MAX);
    state_ = State::Pause;
    set_pause_debt();
  }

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
  bool is_dead(const GCObject* o) const {
    return o->marked & otherwhite();
  }
  bool obj_is_white(const GCObject* o) const { return iswhite(o); }
  bool obj_is_black(const GCObject* o) const { return isblack(o); }
  std::int64_t total_bytes() const { return totalbytes_ - debt_; }

  // GC 校验模式（风险登记册）：不变式期内黑不得指向白
  void check_invariant() const {
    if (!keepinvariant(state_)) return;
    for (GCObject* o = allgc_; o; o = o->next) {
      if (!isblack(o)) continue;
      if (o->tt == tt::VTABLE) {
        auto* t = obj::gco2t(o);
        if (t->metatable && iswhite(obj2gco(t->metatable))) fail_inv(o);
        for (std::uint32_t i = 0; i < t->asize; i++)
          if (t->array[i].is_collectable() && iswhite(gc_value(&t->array[i])))
            fail_inv(o);
      }
    }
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

  [[noreturn]] void raise_oom() {
    // 宪法 4：分配失败是非局部退出，抛唯一异常类型 Raise。
    // 真实场景由 luaG 把预分配的 memerrmsg 压栈后抛；此处载荷占位槽 0。
    throw lua::Raise{lua::SlotIndex{0}, lua::DeoptReason::Error};
  }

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
      case tt::VLNGSTR:
        return static_cast<std::int64_t>(
            obj::size_strshr(obj::gco2ts(o)->len));
      default:
        return 0;
    }
  }

  // ---- 标记（lgc.c reallymarkobject:339） ----
  void mark_value(const Value* v) {
    if (v->is_collectable() && iswhite(gc_value(v)))
      really_mark(gc_value(v));
  }
  void mark_object(GCObject* o) {
    if (o && iswhite(o)) really_mark(o);
  }
  void really_mark(GCObject* o) {
    marked_ += objsize(o);
    switch (o->tt) {
      case tt::VSHRSTR:
      case tt::VLNGSTR:
        set2black(o);  // 串无引用，直接黑
        break;
      case tt::VTABLE:
        link_gray(o);  // 表入灰名单，稍后遍历
        break;
      default:
        assert(!"M1a: unhandled collectable type in mark");
    }
  }
  void link_gray(GCObject* o) {
    assert(!isgray(o));
    obj::gco2t(o)->gclist = gray_;
    gray_ = o;
    set2gray(o);
  }

  // ---- 传播（lgc.c propagatemark:727 / traversestrongtable:576） ----
  int propagate_one() {
    GCObject* o = gray_;
    nw2black(o);
    gray_ = obj::gco2t(o)->gclist;  // 出灰名单
    return traverse_table(obj::gco2t(o));
  }
  int traverse_table(obj::Table* t) {
    mark_object(t->metatable ? obj2gco(t->metatable) : nullptr);
    for (std::uint32_t i = 0; i < t->asize; i++) mark_value(&t->array[i]);
    for (std::uint32_t i = 0; i < t->nsize; i++) {
      mark_value(&t->node[i].key);
      mark_value(&t->node[i].value);
    }
    return static_cast<int>(t->asize + t->nsize) + 1;
  }

  // ---- 根标记（lgc.c markroots/restartcollection:440） ----
  void mark_roots() {
    mark_value(&registry_);
    for (Value& v : main_stack_) mark_value(&v);
    for (GCObject* o : extra_roots_) mark_object(o);
    roots_.for_each_root(
        [this](void* p) { mark_object(static_cast<GCObject*>(p)); });
  }
  void restart_collection() {
    marked_ = 0;
    gray_ = grayagain_ = nullptr;
    sweepgc_ = nullptr;
    mark_roots();
  }

  // ---- 原子阶段（lgc.c atomic:1543，去弱表/finalizer） ----
  void atomic() {
    state_ = State::Atomic;
    mark_roots();  // registry/栈可能被 API 改动
    while (gray_ != nullptr) propagate_one();
    gray_ = grayagain_;  // 遍历 grayagain（屏障退回的对象）
    grayagain_ = nullptr;
    while (gray_ != nullptr) propagate_one();
    currentwhite_ = otherwhite();  // 翻白：未标记者变死
    assert(gray_ == nullptr);
  }
  void entersweep() { state_ = State::SweepAllgc; }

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
    switch (o->tt) {
      case tt::VTABLE: {
        auto* t = obj::gco2t(o);
        if (t->array) reallocate(t->array, t->asize * sizeof(Value), 0);
        if (t->node) reallocate(t->node, t->nsize * sizeof(obj::Node), 0);
        break;
      }
      case tt::VSHRSTR: {
        auto* ts = obj::gco2ts(o);
        reallocate(o, obj::size_strshr(ts->len), 0);
        return;
      }
      default:
        break;
    }
    reallocate(o, sizeof(obj::Table), 0);  // 表头尺寸上界
  }

  void free_all() {  // luaC_freeallobjects：全释放（lua_close 路径）
    GCObject* o = allgc_;
    while (o) {
      GCObject* next = o->next;
      free_object(o);
      o = next;
    }
    allgc_ = nullptr;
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

  // ---- 屏障实现 ----
  void barrier_forward(GCObject* o, GCObject* v) {
    if (keepinvariant(state_)) {
      really_mark(v);  // 恢复不变式
    } else if (issweepphase(state_)) {
      makewhite(o);  // 清除期：把 o 着白避免重复屏障
    }
  }
  void barrier_back_(GCObject* o) {
    // 退回灰：链入 grayagain，原子阶段重访
    obj::gco2t(o)->gclist = grayagain_;
    grayagain_ = o;
    set2gray(o);
  }

  void fail_inv(const GCObject*) const {
    assert(!"tri-color invariant violated: black -> white");
  }

  static void* default_realloc(void* p, std::size_t, std::size_t n) {
    return n == 0 ? (std::free(p), nullptr) : std::realloc(p, n);
  }

  ReallocFn realloc_fn_;
  RootTable& roots_;
  // 链表
  GCObject* allgc_ = nullptr;
  GCObject* gray_ = nullptr;
  GCObject* grayagain_ = nullptr;
  GCObject** sweepgc_ = nullptr;  // 增量 sweep 游标（lgc.c sweepgc）
  // 记账（lstate.h）
  std::int64_t totalbytes_ = 4096;
  std::int64_t debt_ = 0;
  std::int64_t marked_ = 0;
  int gcpause_ = 250;  // LUAI_GCPAUSE
  // 状态
  std::uint8_t currentwhite_ = color::WHITE0;
  State state_ = State::Pause;
  bool stopped_ = false;
  bool sweep_reached_end_ = false;
  // 根
  Value registry_{};
  std::vector<Value> main_stack_;
  std::vector<GCObject*> extra_roots_;
};

}  // namespace lua::gc

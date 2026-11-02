// hostsurface: exempt —— 本文件验的是**解释器内部**三件事能不能共存
//   （协程 / GC / 错误展开，宪法 3/4/5），内部形状就是它的被测对象。
//   豁免写在文件里而不是检查工具的名单里，是为了让"谁被豁免了"grep 得出来。
// M5 spike：协程体 + 挂起帧销毁 + __close 展开的最小闭环。
// 验证宪法 3/4/5 能否共存（PLAN §4：先于 M1 做）。
//
// 验证点：
//  S1 每个 Lua 协程 = 一个 C++ 协程；yield 跨多层 Lua 帧（手动 CI 链，无原生递归）
//  S2 栈跨挂起搬移：恢复后按索引重新 load（宪法 3 铁律）；实证挂起前捕获的裸指针已悬垂
//  S3 挂起帧 destroy()：标准说"控制视为离开函数"→ 挂起点的在作用域局部变量
//     析构器**会**运行，然后 promise 析构。spike 实测推翻了"destroy 只跑 promise
//     析构"的错误说法。根进 promise 的真实理由：GC 需要统一可发现的根集
//     （promise 地址固定；局部变量散落且 GC 无法判活），不是析构语义。
//  S4 Raise 从 C 函数抛出 → 循环边界转值 → 状态机展开 CI 链（宪法 4 唯一转换点）
//  S5 __close 可 yield：错误展开停在 close、yield、close 完成后继续展开 —— CIST_CLSRET 等价物
//  S6 C 函数不能 yield：类型系统保证（普通函数指针）（宪法 5）
//  S7 挂起期间 GC：栈槽 + promise 根块是根；无引用对象被回收
//  S8 无保护帧：协程以错误状态终结，值留槽位，根随 destroy 清理
//
// 工具链实测（详见 ADR-0005 附录）：try 块内 co_yield 在 C++20 曾被禁，
// 现行标准已移除该禁令（clang 22 / GCC 15 实测均接受）。本设计仍把 co_yield
// 放在 try 外、catch 只做"异常→值"转换——不是不能，而是：handler 带活动异常
// 挂起是语义雷区，且 __close 展开本就需要显式 pending 数据。

#include <coroutine>
#include <deque>
#include <memory>
#include <optional>
#include <print>
#include <type_traits>
#include <utility>
#include <vector>

import lua.core;
import lua.err;
import lua.gc;

static int g_total = 0, g_passed = 0;
#define CHECK(name, cond)                       \
  do {                                          \
    ++g_total;                                  \
    if (cond) { ++g_passed; std::print("  PASS {}\n", name); } \
    else std::print("  FAIL {}\n", name);       \
  } while (0)

// ---------- 迷你非移动 GC 堆（ADR-0003） ----------
struct Obj {
  int id;
  bool marked = false;
};
struct Value {
  Obj* obj = nullptr;
  int ival = 0;
};

class MiniHeap {
 public:
  Obj* create() {  // 先入 allgc 链再返回（宪法 4 健全性前提）
    auto o = std::make_unique<Obj>();
    o->id = next_++;
    Obj* raw = o.get();
    all_.push_back(std::move(o));
    return raw;
  }
  void clear() { all_.clear(); }  // 场景隔离
  void collect(lua::gc::RootTable& roots, const std::vector<Value>& stack) {
    for (auto& o : all_) o->marked = false;
    for (const Value& v : stack)
      if (v.obj) v.obj->marked = true;  // 栈槽即根集
    roots.for_each_root(
        [](void* p) { static_cast<Obj*>(p)->marked = true; });  // 根表
    std::erase_if(all_, [](auto& o) { return !o->marked; });
  }
  std::size_t live() const { return all_.size(); }

 private:
  std::vector<std::unique_ptr<Obj>> all_;
  int next_ = 1;
};

// ---------- 协程：每个 Lua 协程一个 C++ 协程（ADR-0002） ----------
struct Thread;

struct YieldMsg {
  enum Kind { Yield, Err, Dead } kind = Yield;
  int value = 0;
};

static int g_promise_dtor = 0;

struct ThreadPromise {
  struct Task {
    using promise_type = ThreadPromise;
    std::coroutine_handle<ThreadPromise> h = nullptr;
    Task(std::coroutine_handle<ThreadPromise> x) : h(x) {}
    Task(Task&& o) noexcept : h(std::exchange(o.h, nullptr)) {}
    ~Task() {
      if (h) h.destroy();
    }
  };
  std::vector<lua::gc::Root<Obj>> roots;  // 根块 = promise 成员（宪法 3）
  YieldMsg last{};

  ThreadPromise() = default;  // 协程参数不映射 promise 构造（走默认构造路径）
  ~ThreadPromise() { ++g_promise_dtor; }  // roots 随之析构 → 注销
  Task get_return_object() {
    return Task{std::coroutine_handle<ThreadPromise>::from_promise(*this)};
  }
  std::suspend_always initial_suspend() noexcept { return {}; }
  std::suspend_always final_suspend() noexcept { return {}; }
  void unhandled_exception() { std::terminate(); }  // spike：循环兜底
  void return_void() {}
  std::suspend_always yield_value(YieldMsg m) {
    last = m;
    return {};
  }
};
using CoHandle = std::coroutine_handle<ThreadPromise>;

// ---------- 迷你 VM：手动 CI 链 + 值驱动展开状态机 ----------
enum Op {
  OP_LOAD, OP_NEWOBJ, OP_NEWROOT, OP_DROP, OP_YIELD, OP_GROW, OP_CALL,
  OP_RETURN, OP_RAISE, OP_OPEN_TBC, OP_CCALL, OP_PROTECT, OP_CAPTURE,
  OP_CHECKPTR,
};
struct Instr {
  Op op;
  int a = 0;
  int b = 0;
};
using Proto = std::vector<Instr>;
static std::vector<Proto> g_protos;

struct Frame {  // CI 等价物：数据，不是原生栈帧
  int fn, pc = 0, base, ret_slot;
  int protected_base = -1;              // pcall 边界
  int close_slot = -1, close_fn = -1;   // to-be-closed（CIST_CLSRET 前身）
  bool in_close = false;
};
struct PendingErr {
  int value_slot;
  lua::DeoptReason reason;
};

struct Thread {
  std::vector<Value> stack{4};
  std::deque<Frame> frames;
  std::optional<PendingErr> pending;  // 展开状态 = 显式数据，跨 yield 存活
  int status = 0;                     // 0 running 1 ok 2 err
  int resume_value = 0;
  CoHandle h = nullptr;
  MiniHeap* mh = nullptr;
  lua::gc::RootTable* roots = nullptr;
  const void* captured = nullptr;  // S2：挂起前捕获的裸指针
  const void* after = nullptr;
  bool local_dtor_ran = false;     // S3
};

static void push_frame(Thread& t, int fn, int ret_slot,
                       int protected_base = -1, bool in_close = false) {
  int base = t.frames.empty() ? 0 : t.frames.back().base + 4;
  if (base + 4 > static_cast<int>(t.stack.size()))
    t.stack.resize(t.stack.size() * 2);  // luaD_growstack：栈会搬移！
  t.frames.push_back(
      Frame{fn, 0, base, ret_slot, protected_base, -1, -1, in_close});
}

using CFn = void (*)(Thread&, int);
static void c_thrower(Thread&, int slot) {
  // C 函数：可抛 Raise（= luaD_throw），不能 yield——类型系统保证（宪法 5）
  throw lua::Raise{lua::SlotIndex{slot}};
}
[[maybe_unused]] static CFn g_cfns[] = {c_thrower};
static_assert(std::is_same_v<CFn, void (*)(Thread&, int)>);  // S6

static void execute_one(Thread& t, const Instr& in) {
  Frame& f = t.frames.back();
  switch (in.op) {
    case OP_LOAD: t.stack[f.base + in.a].ival = in.b; break;
    case OP_NEWOBJ: {
      Obj* o = t.mh->create();
      t.stack[f.base + in.a] = Value{o, o->id};
    } break;
    case OP_NEWROOT: {
      Obj* o = t.mh->create();
      t.h.promise().roots.emplace_back(*t.roots, o);  // 根进 promise（宪法 3）
      t.stack[f.base + in.a] = Value{o, o->id};
    } break;
    case OP_DROP: t.stack[f.base + in.a] = {}; break;
    case OP_YIELD: break;  // 在 vm_loop 里处理（co_yield 只能在协程体内）
    case OP_GROW: t.stack.resize(t.stack.size() * 2); break;
    case OP_CALL: push_frame(t, in.a, f.base + in.b); break;
    case OP_PROTECT:
      push_frame(t, in.a, f.base + in.b, /*protected_base=*/f.base + in.b);
      break;
    case OP_RETURN: {
      Value v = t.stack[f.base + in.a];
      int ret = f.ret_slot, pb = f.protected_base;
      t.frames.pop_back();
      if (ret >= 0) t.stack[ret] = v;
      if (pb >= 0) t.stack[pb + 1].ival = 0;  // pcall 成功：errflag=0
    } break;
    case OP_RAISE: throw lua::Raise{lua::SlotIndex{f.base + in.a}};
    case OP_OPEN_TBC: f.close_slot = f.base + in.a; f.close_fn = in.b; break;
    case OP_CCALL: g_cfns[in.a](t, f.base + in.b); break;
    case OP_CAPTURE: t.captured = &t.stack[f.base + in.a]; break;
    case OP_CHECKPTR: t.after = &t.stack[f.base + in.a]; break;
  }
}

static ThreadPromise::Task vm_loop(Thread& t, int fn) {
  push_frame(t, fn, 0);
  while (!t.frames.empty()) {
    // —— 值驱动展开状态机（此处可以 yield：pending 是显式数据）——
    if (t.pending && !t.frames.back().in_close) {
      Frame& f = t.frames.back();
      if (f.close_slot >= 0) {  // 先跑 __close（它可能 yield）
        int cfn = f.close_fn;
        f.close_slot = -1;
        push_frame(t, cfn, -1, -1, /*in_close=*/true);
        continue;
      }
      if (f.protected_base >= 0) {  // 保护边界：Raise→值 唯一转换点（宪法 4）
        int v = t.stack[t.pending->value_slot].ival;
        int pb = f.protected_base;
        t.frames.pop_back();
        t.stack[pb].ival = v;
        t.stack[pb + 1].ival = 1;  // errflag
        t.pending.reset();
        continue;
      }
      if (t.frames.size() == 1) {  // 无保护帧：以错误终结（S8）
        t.status = 2;
        co_yield YieldMsg{YieldMsg::Err, t.stack[t.pending->value_slot].ival};
        co_return;
      }
      t.frames.pop_back();  // 展开一层
      continue;
    }
    const Instr& in = g_protos[t.frames.back().fn][t.frames.back().pc++];
    if (in.op == OP_YIELD) {  // co_yield 在 try 外（文件头注释说明理由）
      int slot = t.frames.back().base + in.a;
      co_yield YieldMsg{YieldMsg::Yield, t.stack[slot].ival};
      // —— 恢复点：一切按索引重新 load（宪法 3 铁律），不信任何缓存指针 ——
      t.stack[t.frames.back().base + in.a].ival = t.resume_value;
      continue;
    }
    try {
      execute_one(t, in);
    } catch (const lua::Raise& r) {  // 异常只用于"抛"，循环边界转值
      t.pending = PendingErr{static_cast<int>(r.err_value.raw()), r.reason};
    }
  }
  t.status = 1;
  co_yield YieldMsg{YieldMsg::Dead, t.stack[0].ival};
}

// S3 专用：局部 RAII 守卫 + promise 根块，对照 destroy 挂起帧时谁析构
static ThreadPromise::Task s3_body(Thread& t) {
  struct Guard {
    bool& f;
    ~Guard() { f = true; }
  } guard{t.local_dtor_ran};
  Obj* o = t.mh->create();
  t.h.promise().roots.emplace_back(*t.roots, o);
  co_yield YieldMsg{YieldMsg::Yield, o->id};
}

static void proto_setup() {
  g_protos = {
      /*0 S1 main*/ {{OP_CALL, 1, 1}, {OP_RETURN, 1}},
      /*1 S1 mid*/ {{OP_CALL, 2, 1}, {OP_RETURN, 1}},
      /*2 S1 inner*/ {{OP_LOAD, 0, 7}, {OP_YIELD, 0}, {OP_RETURN, 0}},
      /*3 S2 grow-across-suspend*/
      {{OP_LOAD, 0, 5}, {OP_CAPTURE, 0}, {OP_YIELD, 0}, {OP_GROW},
       {OP_CHECKPTR, 0}, {OP_RETURN, 0}},
      /*4 S4 pcall main*/ {{OP_PROTECT, 5, 2}, {OP_LOAD, 0, 123}, {OP_RETURN, 0}},
      /*5 S4 body*/ {{OP_LOAD, 0, 42}, {OP_CCALL, 0, 0}},
      /*6 S5 pcall main*/ {{OP_PROTECT, 7, 2}, {OP_LOAD, 0, 123}, {OP_RETURN, 0}},
      /*7 S5 tbc+raise*/ {{OP_OPEN_TBC, 1, 8}, {OP_LOAD, 0, 99}, {OP_RAISE, 0}},
      /*8 S5 __close yields*/ {{OP_LOAD, 0, 555}, {OP_YIELD, 0}, {OP_RETURN, 0}},
      /*9 S7 roots*/
      {{OP_NEWOBJ, 0}, {OP_NEWROOT, 1}, {OP_NEWOBJ, 2}, {OP_DROP, 2},
       {OP_YIELD, 0}, {OP_RETURN, 0}},
      /*10 S8 unhandled*/ {{OP_LOAD, 0, 77}, {OP_RAISE, 0}},
  };
}

static Thread& fresh(Thread& t, MiniHeap& mh, lua::gc::RootTable& roots) {
  t = Thread{};
  t.mh = &mh;
  t.roots = &roots;
  mh.clear();
  return t;
}

static void start(Thread& t, int fn) {
  auto task = vm_loop(t, fn);
  t.h = task.h;
  task.h = nullptr;  // 所有权移交 thread 对象（模拟 lua_State 持有栈）
}

static YieldMsg resume(Thread& t, int v) {
  t.resume_value = v;
  t.h.resume();
  return t.h.promise().last;
}

int main() {
  proto_setup();
  MiniHeap mh;
  lua::gc::RootTable roots;
  Thread t;

  std::print("== M5 spike：宪法 3/4/5 共存验证 ==\n");

  // S1：yield 跨三层 Lua 帧（CI 链是数据，无原生递归）
  {
    fresh(t, mh, roots);
    start(t, 0);
    auto m1 = resume(t, 0);
    bool depth3 = t.frames.size() == 3;
    auto m2 = resume(t, 9);
    CHECK("S1 yield 跨三层帧", m1.kind == YieldMsg::Yield && m1.value == 7 &&
                                  depth3 && m2.kind == YieldMsg::Dead &&
                                  m2.value == 9);
    t.h.destroy();
  }

  // S2：栈在挂起期间搬移；按索引 reload 正确，捕获的裸指针已悬垂
  {
    fresh(t, mh, roots);
    start(t, 3);
    resume(t, 0);
    auto m = resume(t, 66);
    CHECK("S2 恢复后按索引 reload 值正确", m.kind == YieldMsg::Dead && m.value == 66);
    CHECK("S2 挂起前裸指针已悬垂（实证铁律必要性）",
          t.captured != nullptr && t.captured != t.after);
    t.h.destroy();
  }

  // S3：destroy 挂起帧——挂起点在作用域的局部析构运行，然后 promise 析构
  {
    fresh(t, mh, roots);
    auto task = s3_body(t);
    t.h = task.h;
    task.h = nullptr;
    resume(t, 0);
    int before = g_promise_dtor;
    bool had_root = roots.root_count() == 1;
    t.h.destroy();
    CHECK("S3 destroy：promise 析构 + 根注销",
          had_root && g_promise_dtor == before + 1 && roots.root_count() == 0);
    CHECK("S3 destroy：挂起点在作用域的局部析构运行（标准语义，spike 实证）",
          t.local_dtor_ran);
  }

  // S4：C 函数抛 Raise → 保护边界转值，pcall 语义，协程继续正常跑完
  {
    fresh(t, mh, roots);
    start(t, 4);
    auto m = resume(t, 0);
    CHECK("S4 Raise 穿透 C 边界→pcall 转值→继续执行",
          m.kind == YieldMsg::Dead && m.value == 123 &&
              t.stack[2].ival == 42 && t.stack[3].ival == 1);
    t.h.destroy();
  }

  // S5：错误展开中 __close 执行且 yield，恢复后继续展开到 pcall
  {
    fresh(t, mh, roots);
    start(t, 6);
    auto m1 = resume(t, 0);
    bool close_yielded = m1.kind == YieldMsg::Yield && m1.value == 555;
    bool pending_alive = t.pending.has_value();  // 展开状态跨 yield 存活
    auto m2 = resume(t, 1);
    CHECK("S5 __close 中 yield（CIST_CLSRET 等价物）",
          close_yielded && pending_alive);
    CHECK("S5 close 完成后继续展开到 pcall",
          m2.kind == YieldMsg::Dead && m2.value == 123 &&
              t.stack[2].ival == 99 && t.stack[3].ival == 1);
    t.h.destroy();
  }

  // S6：C 函数 = 普通函数指针，类型系统层面无法 yield（宪法 5）
  {
    CHECK("S6 C 函数不能 yield（类型系统保证）",
          (std::is_same_v<CFn, void (*)(Thread&, int)>));
  }

  // S7：挂起期间 GC——栈槽根 + promise 根块保活，无引用者回收
  {
    fresh(t, mh, roots);
    start(t, 9);
    auto m = resume(t, 0);
    bool three = mh.live() == 3;
    mh.collect(roots, t.stack);
    CHECK("S7 挂起期 GC：栈根+promise 根保活，无引用回收",
          m.kind == YieldMsg::Yield && three && mh.live() == 2);
    t.h.destroy();
    CHECK("S7 destroy 后根表清空", roots.root_count() == 0);
  }

  // S8：无保护帧——错误终结，值留槽位
  {
    fresh(t, mh, roots);
    start(t, 10);
    auto m = resume(t, 0);
    CHECK("S8 未处理错误：Err 终结 + 值留槽位",
          m.kind == YieldMsg::Err && m.value == 77 && t.status == 2 &&
              t.stack[0].ival == 77);
    t.h.destroy();
  }

  std::print("== M5 spike: {}/{} ==\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}

// M1a GC 单元测试：三色增量核心（PLAN §4 M1 退出标准的载体）。
// 覆盖：垃圾回收 / 根保活 / 传递闭包 / 环 / 增量单步 + 三色不变式校验 /
// 前向与后向屏障（含无屏障 bug 复现对照组）/ 分配失败注入（Raise）/ 无泄漏。
#include <cstdlib>
#include <print>
#include <vector>

#include "mem_validator.h"

import lua.core;
import lua.err;
import lua.gc;
import lua.obj;

static int g_total = 0, g_passed = 0;
#define CHECK(name, cond)                                       \
  do {                                                          \
    ++g_total;                                                  \
    if (cond) { ++g_passed; std::print("  PASS {}\n", name); }  \
    else std::print("  FAIL {}\n", name);                       \
  } while (0)

using namespace lua;
using gc::Collector;
using gc::RootTable;

// 记账分配器：跟踪 live 字节（验证无泄漏）+ 可注入失败
struct TestAlloc {
  std::size_t limit = SIZE_MAX;
  std::size_t live = 0;
  std::size_t allocs = 0, frees = 0;
  // >0 时让接下来这么多次分配**直接失败**（比 limit 更精确：能指定"就是这一次
  // 分配失败"，用来压"某个操作内部的可失败分配 → 紧急回收"那条路）。
  // 紧急回收自己几乎不从 Collector 分配，所以减到 0 之后重试就能成功。
  int fail_next = 0;

  void* realloc_fn(void* p, std::size_t osize, std::size_t nsize) {
    if (nsize == 0) {
      if (p) { std::free(p); ++frees; live -= osize; }
      return nullptr;
    }
    if (fail_next > 0) { --fail_next; return nullptr; }
    if (live + nsize > limit) return nullptr;  // 注入失败
    void* np = std::realloc(p, nsize);
    if (np) { live += nsize - osize; ++allocs; }
    return np;
  }
};

static Value gcv(GCObject* o) {
  Value v;
  set_gc(&v, o);
  return v;
}

// 注意：TestAlloc 必须比 Collector 先声明（后析构）——~Collector 还要用它记账
/// 弱性**必须经由元表的 `__mode` 得到**。M1b 那批测试是直接 `set_mode` 喂字段，
/// 于是"谁去写字段"这件事从来没被测过——第八批实测：Lua 侧弱表两百万次迭代
/// 都不清（`closure.lua` 因此死循环），而 T11-T17 一直全绿。这正是 git:AGENTS.md §1.3
/// 说的"造出假信心的检查"：**机器件被测过 ≠ 接线存在**。
/// 现在 mode 字段整个删掉了（5.5 的 Table 里就没有这一项，`traversetable`
/// 每轮现场 `getmode`），弱性只能从元表来，测试也就必须造元表。
static void make_weak(Collector& c, obj::Table* t, std::string_view mode) {
  c.init_mode_name();  // 标记期不许分配 ⇒ "__mode" 的名字要提前备好
  auto* mt = c.new_table(0, 1);
  c.add_root(mt);
  Value k, v;
  set_gc(&k, reinterpret_cast<GCObject*>(c.new_string("__mode")));
  set_gc(&v, reinterpret_cast<GCObject*>(c.new_string(mode)));
  c.t_set(mt, k, v);
  c.set_metatable(t, mt);
}

struct Fixture {
  RootTable rt;
  TestAlloc alloc;
  Collector c;
  explicit Fixture(std::size_t limit = SIZE_MAX) : c(rt) {
    alloc.limit = limit;
    c.set_allocator([this](void* p, std::size_t o, std::size_t n) {
      return alloc.realloc_fn(p, o, n);
    });
    c.stop();  // 测试手动驱动状态机
  }
  void run_to_pause() {
    int steps = 0;
    while (c.state() != gc::State::Pause && ++steps < 10000) c.single_step();
  }
};

int main() {
  std::print("== M1a GC 单元测试 ==\n");

  // T1: 垃圾全收，根保活
  {
    Fixture f;
    auto* live = f.c.new_table(1);
    f.c.add_root(live);
    for (int i = 0; i < 99; i++) (void)f.c.new_table(1);
    CHECK("T1a 分配 100 对象", f.c.object_count() == 100);
    f.c.full_gc();
    CHECK("T1b 垃圾回收，根保活", f.c.object_count() == 1);
    CHECK("T1c 根对象仍在 allgc", f.c.in_allgc(live));
  }

  // T2: 传递闭包——s 只被 t 引用，t 活着 s 就活着
  {
    Fixture f;
    auto* t = f.c.new_table(2);
    auto* s = f.c.new_string("0-based");
    f.c.add_root(t);
    f.c.set_array(t, 0, gcv(s));
    f.c.full_gc();
    CHECK("T2 传递引用保活（t→s 均存活）",
          f.c.object_count() == 2 && f.c.in_allgc(t) && f.c.in_allgc(s));
  }

  // T3: 环——无根环全收，有根环全活
  {
    Fixture f;
    auto* a = f.c.new_table(1);
    auto* b = f.c.new_table(1);
    f.c.set_array(a, 0, gcv(b));
    f.c.set_array(b, 0, gcv(a));  // a↔b 环
    f.c.full_gc();
    CHECK("T3a 无根环整体回收", f.c.object_count() == 0);

    auto* x = f.c.new_table(1);
    auto* y = f.c.new_table(1);
    f.c.set_array(x, 0, gcv(y));
    f.c.set_array(y, 0, gcv(x));
    f.c.add_root(x);
    f.c.full_gc();
    CHECK("T3b 有根环整体保活", f.c.object_count() == 2);
  }

  // T4: 增量单步 + 每步校验三色不变式（风险登记册的 GC 校验模式）
  {
    Fixture f;
    auto* root = f.c.new_table(5);
    f.c.add_root(root);
    for (int i = 0; i < 5; i++) {
      auto* t = f.c.new_table(1);
      f.c.set_array(root, static_cast<std::uint32_t>(i), gcv(t));
      (void)f.c.new_string("garbage-string");  // 垃圾
    }
    int steps = 0;
    do {
      f.c.single_step();
      f.c.check_invariant();  // 不变式期内黑不得指白
    } while (f.c.state() != gc::State::Pause && ++steps < 10000);
    CHECK("T4a 增量周期在有限步内完成", f.c.state() == gc::State::Pause);
    CHECK("T4b 增量结果 = 全标结果（6 活对象）", f.c.object_count() == 6);
  }

  // T5: 前向屏障——传播中途，黑表写入新白对象
  {
    Fixture f;
    auto* t = f.c.new_table(1);
    f.c.add_root(t);
    f.c.full_gc();          // t 黑（一轮结束）
    f.c.single_step();      // Pause→Propagate，根标记（t 灰）
    f.c.single_step();      // t 出灰 → 黑
    CHECK("T5a t 已变黑", f.c.obj_is_black(t));
    auto* fresh = f.c.new_table(0);  // 白，非根
    f.c.set_array(t, 0, gcv(fresh));  // 黑→写白，触发前向屏障
    f.run_to_pause();
    CHECK("T5b 屏障保活", f.c.in_allgc(fresh));
  }

  // T5c: 对照组——绕过屏障直接写，对象被错误回收（实证屏障是义务）
  {
    Fixture f;
    auto* t = f.c.new_table(1);
    f.c.add_root(t);
    f.c.full_gc();
    f.c.single_step();
    f.c.single_step();
    auto* fresh = f.c.new_table(0);
    t->array[0] = gcv(fresh);  // 故意绕过屏障（模拟忘写屏障的 bug）
    f.run_to_pause();
    CHECK("T5c 无屏障 → 对象被收（bug 复现，证明屏障不可省）",
          !f.c.in_allgc(fresh));
  }

  // T6: 后向屏障——黑表退回灰，原子阶段重访
  {
    Fixture f;
    auto* t = f.c.new_table(1);
    f.c.add_root(t);
    f.c.full_gc();
    f.c.single_step();
    f.c.single_step();  // t 黑
    auto* fresh = f.c.new_table(0);
    Value v = gcv(fresh);
    f.c.barrier_back(t, &v);  // 后向屏障：t 退回 grayagain
    t->array[0] = v;
    f.run_to_pause();
    CHECK("T6 后向屏障：t 重访后 fresh 保活", f.c.in_allgc(fresh));
  }

  // T7: 分配失败注入——Raise 而非崩溃；构造对 GC 原子化后失败零痕迹
  //（子块先分配、失败自清、表头最后分配——入链后无可失败操作）
  {
    Fixture f(/*limit=*/4096);
    bool raised = false;
    try {
      (void)f.c.new_table(1024 * 1024);  // 数组必超预算
    } catch (const Raise&) {
      raised = true;
    }
    CHECK("T7a OOM 抛 Raise（构造函数后门）", raised);
    CHECK("T7b 失败零痕迹（表头未分配，子块已自清）",
          f.c.object_count() == 0 && f.alloc.live == 0);
  }

  // T7d: 紧急 GC 重试成功——分配失败 → 紧急回收垃圾 → 重试成功
  //（lmem.c callerr 路径；紧急收集不跑终结器）。预算动态测量：对象尺寸
  // 随布局演进（M2 Node 加 next），不硬编码字节数。
  {
    Fixture f;
    for (int i = 0; i < 50; i++) (void)f.c.new_table(8);  // 无根垃圾
    f.alloc.limit = f.alloc.live + 100;  // 余量不足一个表（数组 256B 必败）
    std::size_t before = f.c.object_count();
    auto* t = f.c.new_table(8);  // 触发紧急 GC 收垃圾后成功
    CHECK("T7d 紧急 GC 重试：垃圾让位，分配成功",
          before == 50 && t != nullptr && f.c.object_count() == 1);
  }

  // T8: 字符串回收 + 存活
  {
    Fixture f;
    auto* keep = f.c.new_string("keep-me");
    f.c.add_root(keep);
    for (int i = 0; i < 50; i++) (void)f.c.new_string("die-me");
    f.c.full_gc();
    CHECK("T8 字符串：根保活，垃圾回收",
          f.c.object_count() == 1 && f.c.in_allgc(keep));
  }

  // T9: 无泄漏——Collector 析构后分配器 live 归零（含活对象路径）
  {
    TestAlloc alloc;
    {
      RootTable rt;
      Collector c{rt};
      c.set_allocator([&alloc](void* p, std::size_t o, std::size_t n) {
        return alloc.realloc_fn(p, o, n);
      });
      c.stop();
      for (int i = 0; i < 20; i++) {
        (void)c.new_table(4);
        (void)c.new_string("leak-check");
      }
      c.full_gc();
      (void)c.new_table(2);  // 活对象留给 ~Collector 释放
    }
    CHECK("T9 无泄漏（live 字节归零）", alloc.live == 0);
  }

  // T10: 根表 RAII——Root 注销后对象下轮可收
  {
    Fixture f;
    {
      auto* t = f.c.new_table(1);
      gc::Root root{f.rt, t};  // 真实根（栈上 RAII）
      f.c.full_gc();
      CHECK("T10a Root 保活", f.c.in_allgc(t));
    }  // Root 析构 → 注销
    f.c.full_gc();
    CHECK("T10b 注销后回收", f.c.object_count() == 0);
  }

  // ===== M1b：弱表 / ephemeron =====

  // T11: 弱值表——值只被弱表引用则收；值另有根则活
  {
    Fixture f;
    auto* t = f.c.new_table(0, 4);
    make_weak(f.c, t, "v");
    f.c.add_root(t);
    auto* g1 = f.c.new_table(1);  // 只被弱表引用
    Value k1;
    set_int(&k1, 1);
    f.c.test_put(t, 0, k1, gcv(g1));
    auto* g2 = f.c.new_table(1);  // 另有根
    f.c.add_root(g2);
    Value k2;
    set_int(&k2, 2);
    f.c.test_put(t, 1, k2, gcv(g2));
    f.c.full_gc();
    CHECK("T11a 弱值无根 → 收且条目清除",
          !f.c.in_allgc(g1) && f.c.slot_empty(t, 0));
    CHECK("T11b 弱值另有根 → 存活条目完整",
          f.c.in_allgc(g2) && !f.c.slot_empty(t, 1));
  }

  // T12: 弱键（ephemeron）——键无根则键值俱往
  {
    Fixture f;
    auto* t = f.c.new_table(0, 4);
    make_weak(f.c, t, "k");
    f.c.add_root(t);
    auto* k = f.c.new_table(1);  // 弱键，无根
    auto* v = f.c.new_table(1);  // 值只被这个条目引用
    f.c.test_put(t, 0, gcv(k), gcv(v));
    f.c.full_gc();
    CHECK("T12a 键死 → 值不经键标记，俱收",
          !f.c.in_allgc(k) && !f.c.in_allgc(v));
    CHECK("T12b 条目清除，死键留槽不断链",
          f.c.slot_empty(t, 0) && f.c.key_dead(t, 0));
  }

  // T13: ephemeron 本质——值仅因键活着而活着
  {
    Fixture f;
    auto* t = f.c.new_table(0, 4);
    make_weak(f.c, t, "k");
    f.c.add_root(t);
    auto* k = f.c.new_table(1);
    f.c.add_root(k);  // 键有根
    auto* v = f.c.new_table(1);  // 值只靠"键活着"过
    f.c.test_put(t, 0, gcv(k), gcv(v));
    f.c.full_gc();
    CHECK("T13 键活 → 值经 ephemeron 标记而活",
          f.c.in_allgc(k) && f.c.in_allgc(v) && !f.c.slot_empty(t, 0));
  }

  // T14: ephemeron 链跨表收敛（强制走 converge_ephemerons 定点循环）
  // 时序：t1/t2 已黑 → 传播期写入触发后向屏障退回 grayagain →
  // 原子期先访 t2（键 Y 尚白 → hasww → 入 ephemeron 链）→ 访 t1 标 Y →
  // converge 轮重访 t2 → 标 Z。没有收敛循环 Z 必死。
  {
    Fixture f;
    auto* t1 = f.c.new_table(0, 4);
    auto* t2 = f.c.new_table(0, 4);
    make_weak(f.c, t1, "k");
    make_weak(f.c, t2, "k");
    // 根顺序决定 grayagain 出链序（LIFO）：t2 先被遍历 → 键 Y 尚白 →
    // hasww → 入 ephemeron 链 → 只有 converge 定点循环能救活 Z
    f.c.add_root(t2);
    f.c.add_root(t1);
    f.c.full_gc();  // t1/t2 黑
    f.c.single_step();
    f.c.single_step();  // 新周期，t1/t2 黑
    auto* x = f.c.new_table(0);
    auto* y = f.c.new_table(0);
    auto* z = f.c.new_table(0);
    f.c.add_root(x);  // 只有 X 有根
    f.c.test_put(t1, 0, gcv(x), gcv(y));  // t1: X→Y，屏障退回灰
    f.c.test_put(t2, 0, gcv(y), gcv(z));  // t2: Y→Z（grayagain: t2→t1）
    f.run_to_pause();
    CHECK("T14 ephemeron 链 X→Y→Z 收敛保活（converge 定点）",
          f.c.in_allgc(x) && f.c.in_allgc(y) && f.c.in_allgc(z));
    CHECK("T14b 定点循环确实被需要（≥1 轮重传播，非顺序巧合）",
          f.c.converge_rounds() >= 1);
  }

  // T15: 全弱表——任一侧死则条目清除（活键也留不住死值的条目）
  {
    Fixture f;
    auto* t = f.c.new_table(0, 4);
    make_weak(f.c, t, "kv");
    f.c.add_root(t);
    auto* k = f.c.new_table(1);
    f.c.add_root(k);  // 键有根
    auto* v = f.c.new_table(1);  // 值无根
    f.c.test_put(t, 0, gcv(k), gcv(v));
    f.c.full_gc();
    CHECK("T15 全弱：值死 → 条目清除，键对象本身存活",
          f.c.in_allgc(k) && !f.c.in_allgc(v) && f.c.slot_empty(t, 0));
  }

  // T16: 字符串是"值"——弱值表永不清串（iscleared 顺手标记）
  {
    Fixture f;
    auto* t = f.c.new_table(0, 4);
    make_weak(f.c, t, "v");
    f.c.add_root(t);
    auto* s = f.c.new_string("interned-like");  // 无根
    Value k;
    set_int(&k, 7);
    f.c.test_put(t, 0, k, gcv(s));
    f.c.full_gc();
    CHECK("T16 弱值表的串值不被清除（C 语义：strings are values）",
          f.c.in_allgc(s) && !f.c.slot_empty(t, 0));
  }

  // T17: 含弱表的完整增量周期，每步跑不变式校验（弱表豁免，强表严格）
  {
    Fixture f;
    auto* strong = f.c.new_table(2);
    auto* weak = f.c.new_table(0, 4);
    make_weak(f.c, weak, "k");
    f.c.add_root(strong);
    f.c.add_root(weak);
    auto* payload = f.c.new_table(1);
    f.c.set_array(strong, 0, gcv(payload));  // 强引用
    Value k;
    set_int(&k, 1);
    f.c.test_put(weak, 0, k, gcv(payload));  // 弱引用同一对象
    int steps = 0;
    do {
      f.c.single_step();
      f.c.check_invariant();
    } while (f.c.state() != gc::State::Pause && ++steps < 10000);
    // 对象数从 3 涨到 6：make_weak 造了元表 + "__mode" + "k" 三个对象
    // （"__mode" 是 init_mode_name 预 intern 的那一枚，与元表里的是同一个对象）。
    // 这条断言现在**顺带钉住了"弱性来自元表"这件事**——退回手工 set_mode 的话
    // 它会变回 3 而失败。
    CHECK("T17 弱表周期不变式无违例，强引用保活",
          f.c.in_allgc(payload) && f.c.object_count() == 6);
  }

  // ===== M1c：终结器队列（mock 回调）+ 复活 =====

  // T18: 两阶段回收——带终结器垃圾：第 1 轮终结器跑、对象不死；第 2 轮才收
  // 注意：回调捕获的局部量必须声明在 Fixture **之前**——~Collector 会跑
  // 全部待终结器（free_all），回调若触发时局部量已析构即 use-after-scope。
  {
    int runs = 0;
    Fixture f;
    auto* t = f.c.new_table(1);
    f.c.set_finalizer(t, [&](Collector&, GCObject*) { ++runs; });
    // 不挂根 → 垃圾
    f.c.full_gc();
    CHECK("T18a 第 1 轮：终结器恰好跑一次，对象本周期不死",
          runs == 1 && f.c.in_allgc(t));
    f.c.full_gc();
    CHECK("T18b 第 2 轮：无复活则回收，终结器不重跑",
          runs == 1 && !f.c.in_allgc(t));
  }

  // T19: 复活——终结回调里 add_root，对象在"自己的"第 2 轮存活
  {
    int runs = 0;  // 必须先于 Fixture 声明（同 T18 的生命周期约束）
    Fixture f;
    auto* t = f.c.new_table(1);
    f.c.set_finalizer(t, [&](Collector& c, GCObject* o) {
      ++runs;
      c.add_root(o);  // mock __gc 里把对象存进根（复活）
    });
    f.c.full_gc();  // 终结 + 复活
    f.c.full_gc();  // 复活后的对象被根保活
    CHECK("T19 复活：两轮后仍存活且只终结一次",
          runs == 1 && f.c.in_allgc(t));
  }

  // T20: 可达对象不终结（留在 finobj 链）
  {
    int runs = 0;  // T20 的回调恰在 ~Collector（关闭全终结）时首跑，必须先声明
    Fixture f;
    auto* t = f.c.new_table(1);
    f.c.set_finalizer(t, [&](Collector&, GCObject*) { ++runs; });
    f.c.add_root(t);
    f.c.full_gc();
    CHECK("T20 可达对象不终结，仍在 finobj",
          runs == 0 && f.c.is_alive(t) && f.c.finobj_count() == 1 &&
              f.c.is_finalized(t));
  }

  // T21: 增量终结——CallFin 态每步只跑一个（CWUFIN）
  {
    int runs = 0;
    Fixture f;
    for (int i = 0; i < 3; i++) {
      auto* t = f.c.new_table(1);
      f.c.set_finalizer(t, [&](Collector&, GCObject*) { ++runs; });
    }
    f.c.run_until(gc::State::CallFin);  // 标记+清扫完成，停在终结阶段
    CHECK("T21a 到达 CallFin 时 3 个待终结",
          runs == 0 && f.c.pending_finalizers() == 3);
    f.c.single_step();
    CHECK("T21b 一步恰好一个", runs == 1 && f.c.pending_finalizers() == 2);
    f.c.run_until(gc::State::Pause);
    CHECK("T21c 跑完全部终结", runs == 3 && f.c.pending_finalizers() == 0);
  }

  // ===== M1c：分代 =====

  // T22: 进分代——存量全老全黑
  {
    Fixture f;
    auto* t = f.c.new_table(1);
    f.c.add_root(t);
    f.c.full_gc();
    f.c.set_generational(true);
    CHECK("T22 进分代：kind=GenMinor，存量 OLD+黑",
          f.c.kind() == gc::Kind::GenMinor && f.c.age_of(t) == gc::G_OLD &&
              f.c.obj_is_black(t));
  }

  // T23: 年龄迁移 NEW→SURVIVAL→OLD1→OLD；无根年轻对象 minor 即死
  {
    Fixture f;
    f.c.stop(false);
    f.c.set_generational(true);
    auto* keep = f.c.new_table(1);
    f.c.add_root(keep);
    (void)f.c.new_table(1);  // 无根垃圾（NEW）
    f.c.step();  // minor #1
    CHECK("T23a minor#1：垃圾死、幸存者 SURVIVAL",
          f.c.age_of(keep) == gc::G_SURVIVAL && f.c.object_count() == 1);
    f.c.step();  // minor #2
    CHECK("T23b minor#2：SURVIVAL→OLD1", f.c.age_of(keep) == gc::G_OLD1);
    f.c.step();  // minor#3：markold 把 OLD1 推 OLD 并重扫
    CHECK("T23c minor#3：OLD1→OLD 且仍存活",
          f.c.age_of(keep) == gc::G_OLD && f.c.in_allgc(keep));
  }

  // T24: 跨代前向屏障——老黑表写年轻对象 → v 标 OLD0 并存活，计入变老字节。
  // 基线要够大：GCmajorminor 太小时 addedold 会立刻触发 major 切换（C 语义）
  {
    Fixture f;
    auto* base = f.c.new_table(32);  // ~1KB 基线
    f.c.add_root(base);
    f.c.stop(false);
    auto* old = f.c.new_table(1);
    f.c.add_root(old);
    f.c.full_gc();
    f.c.set_generational(true);  // old → OLD 黑
    auto* young = f.c.new_table(0);  // NEW 白，无根
    f.c.set_array(old, 0, gcv(young));  // 前向屏障
    CHECK("T24a 屏障把 young 记为 OLD0",
          f.c.age_of(young) == gc::G_OLD0 && f.c.in_allgc(young));
    f.c.step();  // minor：OLD0→OLD1
    CHECK("T24b minor 后 young 存活且进 OLD1（跨代引用保活）",
          f.c.in_allgc(young) && f.c.age_of(young) == gc::G_OLD1);
  }

  // T25: 后向屏障 age 迁移——TOUCHED1→TOUCHED2→OLD，且键值经重访保活
  {
    Fixture f;
    f.c.stop(false);
    auto* t = f.c.new_table(0, 4);
    f.c.add_root(t);
    f.c.full_gc();
    f.c.set_generational(true);  // t → OLD 黑
    auto* k = f.c.new_table(0);  // 年轻键
    auto* v = f.c.new_table(0);  // 年轻值
    f.c.test_put(t, 0, gcv(k), gcv(v));  // 后向屏障：t→TOUCHED1 回灰
    f.c.step();  // minor#1：原子重访 t 标 k,v；correctgraylists 推 TOUCHED2
    CHECK("T25a minor#1：k/v 经重访保活，t 进 TOUCHED2",
          f.c.in_allgc(k) && f.c.in_allgc(v) &&
              f.c.age_of(t) == gc::G_TOUCHED2);
    f.c.step();  // minor#2：genlink 把 TOUCHED2 转回 OLD
    CHECK("T25b minor#2：t 回 OLD", f.c.age_of(t) == gc::G_OLD);
  }

  // T26: minor→major 切换（变老字节超 minormajor%）。
  // 注意 C 的特例：基线 GCmajorminor 为 0 时 limit=0 → 永不转 major，
  // 所以先立一个有存活集的基线。
  {
    Fixture f;
    auto* base = f.c.new_table(8);  // 基线存活 ~320B
    f.c.add_root(base);
    f.c.full_gc();
    f.c.stop(false);
    f.c.set_generational(true);  // GCmajorminor = 存活字节
    for (int i = 0; i < 10; i++) {
      auto* t = f.c.new_table(1);
      f.c.add_root(t);  // 全部存活 → 逐轮变老 → addedold 累积
    }
    bool saw_major = false;
    for (int i = 0; i < 50 && !saw_major; i++) {
      f.c.step();
      if (f.c.kind() == gc::Kind::GenMajor) saw_major = true;
    }
    CHECK("T26 minor→major 切换（变老超阈值）", saw_major);
  }

  // T27: 分代模式 full_gc（fullgen）+ 出分代（minor2inc）往返
  {
    Fixture f;
    auto* t = f.c.new_table(2);
    f.c.add_root(t);
    f.c.set_generational(true);
    f.c.full_gc();  // fullgen：minor2inc + entergen
    CHECK("T27a fullgen 后仍 GenMinor 且存活",
          f.c.kind() == gc::Kind::GenMinor && f.c.in_allgc(t));
    f.c.set_generational(false);
    f.c.run_until(gc::State::Pause);
    CHECK("T27b 出分代回增量，对象无恙",
          f.c.kind() == gc::Kind::Inc && f.c.in_allgc(t));
  }

  // T28: 分代 + 终结器——finobj 链随 sweepgen 年龄流转，垃圾照终结
  {
    int runs = 0;  // keep 的回调在 ~Collector 时首跑，先于 Fixture 声明
    Fixture f;
    f.c.stop(false);
    f.c.set_generational(true);
    auto* doomed = f.c.new_table(1);
    f.c.set_finalizer(doomed, [&](Collector&, GCObject*) { ++runs; });
    auto* keep = f.c.new_table(1);
    f.c.set_finalizer(keep, [&](Collector&, GCObject*) { ++runs; });
    f.c.add_root(keep);
    f.c.step();  // minor：doomed → tobefnz → finishgencycle 跑终结
    CHECK("T28a minor 内完成终结（doomed），keep 不终结",
          runs == 1 && f.c.is_alive(keep) && f.c.is_finalized(keep));
    f.c.step();  // 下个 minor：doomed（已无终结器、无根）回收
    CHECK("T28b 下个 minor 回收已终结的 doomed", !f.c.in_allgc(doomed));
  }

  // ===== M1c：ltests 风格内存校验器压测 =====
  // 随机图变更 × 混合模式（增量步/full/分代切换/终结/复活），
  // 每次分配全表校验 + osize 提示核对 + 0x5A 投毒。
  {
    int finruns = 0;
    std::size_t live_after_close = 1;
    {
      RootTable rt;
      Collector c{rt};  // rt 后声明先析构？否——c 先析构（逆序），rt 仍活着 ✓
      memval::g_live = 0;
      memval::g_all.next = nullptr;
      c.set_allocator([](void* p, std::size_t o, std::size_t n) {
        return memval::reallocate(p, o, n);
      });
      c.stop();
      std::uint32_t seed = 42;
      auto rnd = [&](int mod) {
        seed = seed * 1103515245u + 12345u;
        return static_cast<int>((seed >> 8) % static_cast<unsigned>(mod));
      };
      std::vector<GCObject*> pool;
      auto prune = [&] {
        // 注意用 is_alive：带终结器的对象挂在 finobj/tobefnz 链，仍活着
        std::erase_if(pool, [&](GCObject* o) { return !c.is_alive(o); });
      };
      for (int round = 0; round < 240; round++) {
        switch (rnd(12)) {
          case 0:
          case 1: {
            auto* t = c.new_table(rnd(4), rnd(2) ? 4 : 0);
            pool.push_back(t);
            if (rnd(4) == 0) {
              bool resurrect = rnd(3) == 0;
              // resurrect 必须按值捕获：它是轮内局部量，回调可能晚数轮才跑
              c.set_finalizer(t, [&, resurrect](Collector& col, GCObject* o) {
                ++finruns;
                if (resurrect) col.add_root(o);
              });
            }
            if (rnd(3) == 0) c.add_root(t);
            break;
          }
          case 2:
          case 3: {
            if (pool.size() > 1) {
              auto* a = obj::gco2t(pool[rnd(pool.size())]);
              GCObject* b = pool[rnd(pool.size())];
              if (a->asize) c.set_array(a, rnd(a->asize), gcv(b));
            }
            break;
          }
          case 4:
          case 5:
            c.full_gc();
            prune();
            break;
          case 6:
            if (c.kind() == gc::Kind::Inc) c.single_step();
            else c.step();
            break;
          case 7:
            if (c.kind() == gc::Kind::GenMinor) {
              c.set_generational(false);
              c.run_until(gc::State::Pause);
            }
            break;
          case 8:
            if (c.kind() == gc::Kind::Inc) c.set_generational(true);
            break;
          case 9:
            if (c.kind() == gc::Kind::Inc) c.run_until(gc::State::Pause);
            break;
          case 10:
            pool.clear();  // 断根：下轮全成垃圾
            break;
          default:
            break;
        }
        prune();  // 任何步/周期都可能回收：每轮结束剔除悬垂池项
        c.check_invariant();
      }
      // 作用域末尾 ~Collector → free_all：终结器收尾 + 全表核对
    }
    live_after_close = memval::g_live;
    CHECK("T30 ltests 校验器压测：零泄漏、零非法块、osize 提示全对",
          live_after_close == 0 && finruns > 0 && memval::g_checks > 100);
  }

  // T31: 三色不变式自检（M5b-2b 缺口 ⑤）。重点是**它必须能响**：两个构建都是
  // RelWithDebInfo（-DNDEBUG），assert 版会被整个编掉、静默空转，所以判定走
  // 返回值而不是 assert。负对照（绕过屏障）不是可选项——没有它，"有一张自检网"
  // 这句话本身就是假的信心。
  {
    Fixture f;
    auto* t = f.c.new_table(1);
    f.c.add_root(t);
    f.c.full_gc();
    f.c.single_step();  // Pause→Propagate，根标记
    f.c.single_step();  // t 出灰 → 黑
    CHECK("T31a 前置：t 已黑", f.c.obj_is_black(t));
    auto* fresh = f.c.new_table(0);
    f.c.set_array(t, 0, gcv(fresh));  // 走屏障：黑指白被前向屏障当场补标
    CHECK("T31b 有屏障 → 自检数到 0 违规", f.c.check_invariant() == 0);
  }
  {
    Fixture f;
    auto* t = f.c.new_table(1);
    f.c.add_root(t);
    f.c.full_gc();
    f.c.single_step();
    f.c.single_step();
    auto* fresh = f.c.new_table(0);
    t->array[0] = gcv(fresh);  // 绕过屏障：黑指白，这就是 bug 本体
    CHECK("T31c 负对照：绕过屏障，自检必须数到违规（网能响）",
          f.c.check_invariant() > 0);
  }
  {
    // 元表单独覆盖一次：它不是 Value 字段，没有 is_collectable 可问，走的是
    // barrier_gc(GCObject*, GCObject*) 那个重载，与数组槽不是同一条代码路。
    // **顺序是承重的**：mt 必须在 full_gc 之后才造，否则它"白且非根"的身份
    // 不成立——第一版把 set_metatable 排在 full_gc 之前，mt 当场被那一轮回收，
    // 后面读它就是 UAF；而常规构建里它 PASS（释放的内存还留着旧字节）。
    // 这就是 PLAN 里"值比对对 use-after-free 天生失明"的现场复现，asan 抓的。
    Fixture f;
    auto* t = f.c.new_table(0);
    f.c.add_root(t);
    f.c.full_gc();
    f.c.single_step();
    f.c.single_step();  // t 黑
    auto* mt = f.c.new_table(0);  // 白、非根
    f.c.set_metatable(t, mt);     // 走屏障：当场补标
    CHECK("T31d 元表走屏障 → 0 违规", f.c.check_invariant() == 0);
    f.run_to_pause();
    CHECK("T31d2 屏障让元表活过一整轮", f.c.in_allgc(mt));
    f.c.full_gc();
    f.c.single_step();
    f.c.single_step();
    auto* mt2 = f.c.new_table(0);
    t->metatable = mt2;  // 绕过屏障裸写（模拟忘调 set_metatable 的代码）
    CHECK("T31e 负对照：裸写元表，自检必须响", f.c.check_invariant() > 0);
  }
  {
    // T31f: 哈希**值**的后向屏障（`t_set` 的新键路径，lua.gc.cppm:459）。
    //
    // **为什么这一格从 C++ 打、而不是补一条 Lua 语料**：bar4-inv/bar5-inv 在
    // `--gc-stress` 下响不了——新建的白对象在存进表之前，至少有一个指令边界躺在
    // "被扫的槽"里，压力档当场把它标了，屏障缺没缺观测不出差别（git:AGENTS.md §4.1 的
    // 镜像：压力档既掩盖 bug，也造不出 bug）。**"响不了"是测出来的**（negctl 的
    // 源码档与插桩档都报这两条变异无人抓到），**"为什么响不了"是推的**。
    // 这里从收集器的产品入口 `t_set` 打进去——VM 执行 `t[k]=v` 调的就是它，与
    // T31d 走 `set_metatable` 同一层级，不是绕过被测函数的裸写（git:AGENTS.md §5
    // "从产品入口还是内部接口"那条判据）。
    Fixture f;
    auto* t = f.c.new_table(0);
    f.c.add_root(t);
    f.c.full_gc();
    f.c.single_step();
    f.c.single_step();  // t 黑
    auto* fresh = f.c.new_table(0);
    Value k;
    set_int(&k, 999);  // 不在数组部分 ⇒ 走 newkey，459 那条屏障在这条路上
    f.c.t_set(t, k, gcv(fresh));
    CHECK("T31f 新键值走后向屏障 → 0 违规", f.c.check_invariant() == 0);
    f.run_to_pause();
    CHECK("T31f2 屏障让新键值活过一整轮", f.c.in_allgc(fresh));
    // 负对照：绕过屏障裸写哈希槽 ⇒ 自检必须响。少了它，上面的"0 违规"可能只是
    // check_invariant 看不见哈希值——那就是一条不可能失败的检查（git:AGENTS.md §1.3）。
    f.c.full_gc();
    f.c.single_step();
    f.c.single_step();
    auto* ghost = f.c.new_table(0);
    bool wrote_val = false;
    for (std::uint32_t i = 0; i < t->nsize; i++) {
      if (t->node[i].value_empty()) continue;
      t->node[i].value = gcv(ghost);  // 裸写：黑表指白值
      wrote_val = true;
      break;
    }
    CHECK("T31f3 负对照：裸写哈希值，自检必须响（网能响）",
          wrote_val && f.c.check_invariant() > 0);
  }
  {
    // T31g: 哈希**键**的后向屏障（`newkey`:1316，C 的 luaC_barrierback(t, key)）。
    // 键与值不是同一条代码路——值屏障在 `t_set` 里、键屏障在 `newkey` 里，摘掉
    // 任一条另一条照旧，所以必须各钉一格（否则"哈希屏障有网"是假的覆盖）。
    Fixture f;
    auto* t = f.c.new_table(0);
    f.c.add_root(t);
    f.c.full_gc();
    f.c.single_step();
    f.c.single_step();  // t 黑
    auto* wk = f.c.new_table(0);  // 白键、非根
    Value one;
    set_int(&one, 1);  // 值不可回收 ⇒ 只有"键"这一条边在赌
    f.c.t_set(t, gcv(wk), one);
    CHECK("T31g 白键走后向屏障 → 0 违规", f.c.check_invariant() == 0);
    f.run_to_pause();
    CHECK("T31g2 屏障让白键活过一整轮", f.c.in_allgc(wk));
    // 负对照：裸写白键 ⇒ 自检必须响（证明 visit_table_entries 真的看键，
    // 不是只标值——T31f3 只覆盖了值那半边）。
    f.c.full_gc();
    f.c.single_step();
    f.c.single_step();
    auto* ghostk = f.c.new_table(0);
    bool wrote_key = false;
    for (std::uint32_t i = 0; i < t->nsize; i++) {
      if (t->node[i].value_empty()) continue;
      t->node[i].key = gcv(ghostk);  // 裸写白键
      wrote_key = true;
      break;
    }
    CHECK("T31g3 负对照：裸写白键，自检必须响（网看得见键）",
          wrote_key && f.c.check_invariant() > 0);
  }

  // T32: GC 参数的 8 位量化编码（lobject.c:62/89）。**读回的不是写进去的值**，
  // 所以"存原值返回原值"这种省事写法会直接错。下面每个期望值都取自参考实测，
  // 不是从代码推的：33→32、77→75、409600→396800（饱和到 0xFF）。
  {
    auto rt = [](unsigned v) {
      return static_cast<long>(Collector::apply_param(Collector::code_param(v), 100));
    };
    CHECK("T32a 默认值原样读回", rt(20) == 20 && rt(50) == 50 && rt(68) == 68 &&
                              rt(250) == 250 && rt(200) == 200 && rt(9600) == 9600);
    CHECK("T32b 量化：33→32、77→75（参考实测）", rt(33) == 32 && rt(77) == 75);
    CHECK("T32c 饱和上限 0xFF → 396800", rt(409600) == 396800 &&
                                         Collector::code_param(10000000) == 0xFF);
    CHECK("T32d 0 与 1 是次正规区，无损", rt(0) == 0 && rt(1) == 1);
    // 单调不减：量化可以丢精度，但不能把大值编成小值
    bool mono = true;
    unsigned prev = 0;
    for (unsigned v = 0; v <= 20000; v += 7) {
      const unsigned cur = static_cast<unsigned>(rt(v));
      if (cur < prev) mono = false;
      prev = cur > prev ? cur : prev;
    }
    CHECK("T32e 编码单调不减（量化只丢精度不反转）", mono);
  }

  // T33: 加载期锚点（M5b-2b 缺口 ②）。锚点表是"对象映到自己"的一张有根的表，
  // 它能不能承重全看两件事：① 上锚那一步自己不出事（参考为此**先把对象临时
  // 压栈**再 luaH_set）；② 解锚真的出账（靠 traversestrongtable 对空槽
  // clearkey——强表遍历此前漏了那条，锚点表就变成只进不出的池子）。
  {
    Fixture f;
    f.c.init_anchor_table();
    auto* keep = f.c.new_table(0);
    f.c.anchor_obj(keep);
    f.c.full_gc();
    f.run_to_pause();
    CHECK("T33a 锚住的无根对象活过一整轮", f.c.in_allgc(keep));
    f.c.unanchor_obj(keep);
    f.c.full_gc();
    f.run_to_pause();
    CHECK("T33b 解锚之后真的放掉（靠强表遍历清死键）", !f.c.in_allgc(keep));
  }
  {
    // T33c 负对照：把"空槽清死键"这条摘掉，T33b 就是错的。
    // 这条不是给锚点表补的装饰——它同时是参考的可观测行为：
    // `t[k]=1; t[k]=nil; k=nil; collectgarbage()` 之后 k 该被回收
    // （参考实测 __gc 会跑）。旧写法无条件 mark_key，被删的键永远被表钉着。
    Fixture f;
    auto* t = f.c.new_table(0, 8);
    f.c.add_root(t);
    auto* key = f.c.new_table(0);
    f.c.t_set(t, gcv(key), gcv(f.c.new_table(0)));
    CHECK("T33c 前置：键在表里", f.c.t_get(t, gcv(key)) != nullptr);
    f.c.t_set(t, gcv(key), Value{});  // 删除：value 置空、键留槽
    f.c.full_gc();
    f.run_to_pause();
    CHECK("T33c 删除残骸的键不钉住对象（参考 traversestrongtable）",
          !f.c.in_allgc(key));
  }
  {
    Fixture f;
    f.c.init_anchor_table();
    auto* a = f.c.new_table(0);
    auto* b = f.c.new_table(0);
    f.c.anchor_obj(a);
    f.c.anchor_obj(b);
    CHECK("T33d 锚点表按对象计数", f.c.anchor_count() == 2);
    f.c.unanchor_obj(a);
    CHECK("T33d 解锚出账", f.c.anchor_count() == 1);
  }
  {
    // T33e：**上锚这一步自己就是一次可失败分配**。参考 luaD_anchorobj 的原话
    // 是 "First, anchor the object temporarily in the stack, **as luaH_set may
    // call an emergency GC**"。少了那条临时锚，插入新键触发的紧急回收会把
    // "正要被锚的对象"当场收掉，然后 t_set 继续往已释放的键上写。
    Fixture f;
    f.c.init_anchor_table();
    auto* victim = f.c.new_table(0);  // 白、非根——正是锚点要救的那种
    f.alloc.fail_next = 1;            // 让 t_set 插新键时的 node 数组分配失败
    f.c.anchor_obj(victim);           // 失败 → 紧急 full_gc → 重试成功
    CHECK("T33e 上锚途中分配失败：正要锚的对象没被那次紧急回收收掉",
          f.c.is_alive(victim));
    f.c.full_gc();
    f.run_to_pause();
    CHECK("T33e 且锚确实生效（下一轮仍活着）", f.c.in_allgc(victim));
  }

  {
    // T34：循环头的派生位 `urgent_` 必须跟着三个标志走。
    //
    // 为什么这条必须有：`execute` 的循环头**每条字节码**只读一次 `urgent()`，
    // 而它是 `(stress_ || inv_check_) && !stopped_` 的**缓存**（债-P4 第二刀：
    // 三次字段读 + 两次短路求值 → 一次 load，实测省 3 条机器指令/字节码）。
    // 缓存漏刷新**不会崩、也不改变正常模式的任何输出**（正常模式它恒假），只会
    // 让 `--gc-stress`/`--inv-check` 静默变成空转 —— 那是"判据永远不响"那一类，
    // 比没有判据更糟。所以每个写者都要在这里过一遍。
    Fixture f;
    // **先确保 GC 在跑**：`urgent_` 的表达式里带 `!stopped_`，而 Fixture 默认
    // 把 GC 停掉（确定性优先）。不先 restart，下面每条断言都会因为
    // `stopped_ == true` 而恒假——那种测试绿得再稳也只是空转。
    f.c.restart();
    CHECK("T34 初始 urgent 为假", !f.c.urgent());
    f.c.set_stress(true);
    CHECK("T34 set_stress(true) 后 urgent 为真", f.c.urgent());
    f.c.stop(true);
    CHECK("T34 stop 之后 urgent 为假（stress 也得让路）", !f.c.urgent());
    // step_bytes 内部会临时解除 stopped：出来必须还原（漏了还原这条会红）。
    f.c.step_bytes(0);
    CHECK("T34 step_bytes 的临时解除不会把 urgent 留成真", !f.c.urgent());
    f.c.restart();
    CHECK("T34 restart 之后 urgent 恢复为真", f.c.urgent());
    f.c.set_stress(false);
    CHECK("T34 set_stress(false) 后 urgent 为假", !f.c.urgent());
    f.c.set_inv_check(true, 1);
    CHECK("T34 set_inv_check(true) 后 urgent 为真", f.c.urgent());
    f.c.stop(true);
    CHECK("T34 stop 之后 inv_check 那条也让路", !f.c.urgent());
    f.c.set_inv_check(false, 1);
    f.c.restart();
    CHECK("T34 全关 + restart 之后 urgent 为假", !f.c.urgent());
  }

  std::print("== M1 GC: {}/{} ==\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}

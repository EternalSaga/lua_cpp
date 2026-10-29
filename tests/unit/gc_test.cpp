// M1a GC 单元测试：三色增量核心（PLAN §4 M1 退出标准的载体）。
// 覆盖：垃圾回收 / 根保活 / 传递闭包 / 环 / 增量单步 + 三色不变式校验 /
// 前向与后向屏障（含无屏障 bug 复现对照组）/ 分配失败注入（Raise）/ 无泄漏。
#include <cstdlib>
#include <print>
#include <vector>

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

  void* realloc_fn(void* p, std::size_t osize, std::size_t nsize) {
    if (nsize == 0) {
      if (p) { std::free(p); ++frees; live -= osize; }
      return nullptr;
    }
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

  // T7: 分配失败注入——Raise 而非崩溃；半成品入链但可被 GC 安全回收
  //（宪法 4 健全性前提：先入链后构造，luaH_new 的字段初始化顺序照抄）
  {
    Fixture f(/*limit=*/4096);
    bool raised = false;
    try {
      (void)f.c.new_table(1024 * 1024);  // 数组必超预算
    } catch (const Raise&) {
      raised = true;
    }
    CHECK("T7a OOM 抛 Raise（构造函数后门）", raised);
    CHECK("T7b 半成品已入链（GC 负责）", f.c.object_count() == 1);
    f.c.full_gc();  // 半成品不可达 → 安全回收（字段已空初始化）
    CHECK("T7c 半成品被回收，无泄漏",
          f.c.object_count() == 0 && f.alloc.live == 0);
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

  std::print("== M1a GC: {}/{} ==\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}

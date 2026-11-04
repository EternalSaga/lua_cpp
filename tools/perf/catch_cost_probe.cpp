// 拆清楚"一次异常的钱花在哪"：
//   A  不抛异常，只把 try 摆在那儿            → try 本身贵不贵？
//   B  从 N 层深处抛、最外层接住，N 变化        → 花钱的是"穿过多少层调用帧"
//   C  同样的 12 层，但中途设一个"接住再重抛"    → 中间那次 catch 到底多花多少
//
//   clang++ -O2 -std=c++23 tools/perf/catch_cost_probe.cpp -o /tmp/cc && /tmp/cc
#include <chrono>
#include <cstdio>

namespace {
struct Raise { int a; };
struct Guard { long* p; ~Guard() { if (p) ++*p; } };
long side = 0;

// 每层两个待析构对象：真实 VM 的帧里有 RAII（GC 根句柄），不注册清理就测不准
__attribute__((noinline)) void rec(int depth) {
  Guard a{const_cast<long*>(&side)}; Guard b{const_cast<long*>(&side)};
  if (depth > 0) rec(depth - 1);
  else if (depth == -99) throw Raise{1};      // 永不触发：让 try 存在但不抛
}
__attribute__((noinline)) void rec_throw(int depth) {
  Guard a{const_cast<long*>(&side)}; Guard b{const_cast<long*>(&side)};
  if (depth > 0) rec_throw(depth - 1);
  else throw Raise{depth};
}

// C 组：中途第 mid 层接住再重抛（模拟 execute 内层 try 对 yield 做的事）
__attribute__((noinline)) void rec_rethrow(int depth, int mid) {
  Guard a{const_cast<long*>(&side)}; Guard b{const_cast<long*>(&side)};
  if (depth == mid) {
    try { rec_rethrow(depth - 1, mid); } catch (const Raise&) { side++; throw; }
  } else if (depth > 0) {
    rec_rethrow(depth - 1, mid);
  } else {
    throw Raise{depth};
  }
}

template <class F>
double ns(long iters, F f) {
  auto t0 = std::chrono::steady_clock::now();
  for (long i = 0; i < iters; i++) f();
  auto t1 = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::nano>(t1 - t0).count() / iters;
}
}  // namespace

int main() {
  const long N = 300000;

  puts("A) 不抛异常，try 摆在那儿贵不贵？（同一段工作，有 try vs 没 try）");
  double no_try = ns(N, [] { rec(6); });
  double with_try = ns(N, [] { try { rec(6); } catch (const Raise&) { side++; } });
  printf("   没 try: %6.1f ns    有 try: %6.1f ns   ⇒ 差 %.1f ns（**几乎为零**）\n\n",
         no_try, with_try, with_try - no_try);

  puts("B) 抛一次，成本随「穿过多少层调用帧」怎么走？");
  for (int d : {0, 2, 4, 8, 12, 16}) {
    double v = ns(N, [&] { try { rec_throw(d); } catch (const Raise&) {} });
    printf("   %2d 层: %7.1f ns\n", d + 1, v);
  }
  puts("");

  puts("C) 同样 12 层，中途加一次「接住再重抛」，多花多少？");
  double direct = ns(N, [] { try { rec_throw(11); } catch (const Raise&) {} });
  double mid6 = ns(N, [] { try { rec_rethrow(11, 6); } catch (const Raise&) {} });
  double mid1 = ns(N, [] { try { rec_rethrow(11, 1); } catch (const Raise&) {} });
  printf("   一次展开到底:            %7.1f ns\n", direct);
  printf("   第 6 层接住再重抛:        %7.1f ns   (多 %.0f ns)\n", mid6, mid6 - direct);
  printf("   第 1 层接住再重抛:        %7.1f ns   (多 %.0f ns)\n", mid1, mid1 - direct);
  puts("\n   ⇒ 中间那次 catch 的钱 ≈ 一次「固定开销」，不是把整段展开重走一遍。");
  return 0;
}

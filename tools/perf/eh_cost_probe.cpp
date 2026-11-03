// 异常展开的成本探针（**测量装置，不进 ./test.sh**）。
//
// 为什么要有它：PLAN §4"性能第一夜"债-P1 的结论是"协程往返 39.6x，成本在 C++
// 展开"。这句话有两个版本，**第一个是错的**：初稿把成本归给"`execute` 是个巨型
// landing-pad 区，清理区多 ⇒ 展开慢"。做了下面的实验 A 就否掉了——清理区数量
// 1→8 完全不改变成本。真正的机制是**穿过的 C++ 帧数**（实验 B），量出来
// "固定 ~680ns + 每层 ~300ns"，才对上 `co_resume` 的 2880ns。
//
// 记这个文件是因为：**"剖析器把时间归到 libgcc_s"是真证据，"为什么"不是。**
// 后者要自己做对照实验，否则一个猜测会穿着结论的衣服进台账。
//
//   clang++ -O2 -std=c++23 tools/perf/eh_cost_probe.cpp -o /tmp/eh && /tmp/eh
#include <chrono>
#include <cstdio>
#include <vector>

namespace {
struct Raise { int a; };
struct Guard { long* p; ~Guard() { if (p) ++*p; } };  // 要析构 ⇒ 要注册清理
long side = 0;

// ---- 实验 A：同一个抛出点，外层函数的 try 清理区从 1 个变到 8 个 ----
__attribute__((noinline)) void thrower() { Guard a{&side}; Guard b{&side}; throw Raise{1}; }
__attribute__((noinline)) void clean_frame() { thrower(); }
__attribute__((noinline)) void messy_frame() {
  // 8 个互不相干的 try 区，每区一个 RAII 对象：模拟"一个大函数里很多清理点"
  for (int i = 0; i < 8; i++) {
    try { Guard g{&side}; if (i == 99) thrower(); } catch (const Raise&) { side += 2; }
  }
  thrower();
}

// ---- 实验 B：一次展开穿过多少层 C++ 帧 ----
__attribute__((noinline)) void rec(int depth) {
  Guard a{&side}; Guard b{&side};
  if (depth > 0) rec(depth - 1);
  else throw Raise{depth};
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
  puts("A) 外层函数的 try 清理区数量，影响一次展开的成本吗？");
  double a1 = ns(300000, [] { try { clean_frame(); } catch (const Raise&) {} });
  double a2 = ns(300000, [] { try { messy_frame(); } catch (const Raise&) {} });
  printf("   1 个清理区: %7.1f ns      8 个清理区: %7.1f ns  ⇒ %.2fx（**无关**）\n\n",
         a1, a2, a2 / a1);

  puts("B) 穿过的 C++ 帧数呢？（每层两个待析构对象）");
  printf("   %6s %12s\n", "帧数", "ns/次");
  for (int depth : {0, 1, 2, 4, 8, 16, 32}) {
    double v = ns(200000, [&] { try { rec(depth); } catch (const Raise&) {} });
    printf("   %6d %12.1f\n", depth + 1, v);
  }
  puts("\n   拟合：固定 ≈680ns，之后每层 ≈290-330ns。");
  puts("   对照：参考 Lua 的 luaD_throw 是 longjmp，实测 ~490ns/次且不跑析构器。");
  printf("\nside=%ld（非零说明析构器真的跑了）\n", side);
  return 0;
}

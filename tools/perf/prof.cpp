// 采样剖析器（**测量装置，不进 ./test.sh**，与 ffi_bench 同一档）。
//
// 为什么不用 perf：这台机器没有 perf 二进制。这里用 ITIMER_PROF + SIGPROF 以
// ~1kHz 抓 RIP，跑完把原始地址写文件，离线用 `addr2line -f -C -i -e` 符号化。
// 目标编成 **-no-pie**，运行期地址 == 文件里的 vaddr，addr2line 可以直接吃。
//
//   build/prof script.lua > /dev/null
//   build/prof --samples=out.txt script.lua
//   sort out.txt | uniq -c | sort -rn | head   # 再喂 addr2line
//
// 与 vmrun 的区别：跑**文件**、走 print 的正常输出、不开调试打印。
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

import lua.core;
import lua.err;
import lua.obj;
import lua.state;
import lua.vm;
import lua.load;
import lua.libs;
import lua.gc;
import lua.parse;
import lua.ast;
import lua.proto;

using namespace lua;
using state::VM;
using state::kMultRet;

namespace {
std::vector<std::uintptr_t> g_samples;
std::uintptr_t g_overflow = 0;   // 装不下了记一个哨兵，别让剖析器自己变成 bug 源

void on_prof(int, siginfo_t*, void* uc) {
  const auto* ctx = static_cast<ucontext_t*>(uc);
  g_samples.push_back(static_cast<std::uintptr_t>(
      ctx->uc_mcontext.gregs[REG_RIP]));
}

void start_sampling() {
  g_samples.reserve(1 << 20);
  struct sigaction sa{};
  sa.sa_sigaction = on_prof;
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&sa.sa_mask);
  if (sigaction(SIGPROF, &sa, nullptr) != 0) std::perror("prof: sigaction");
  itimerval t{};
  t.it_interval = {0, 1000};      // 1ms（tv_usec 必须 < 1e6，写 1000000 setitimer 直接 EINVAL）
  t.it_value = t.it_interval;
  if (setitimer(ITIMER_PROF, &t, nullptr) != 0) std::perror("prof: setitimer");
  itimerval probe{};
  getitimer(ITIMER_PROF, &probe);
  std::fprintf(stderr, "prof: timer armed interval=%ldus\n",
               static_cast<long>(probe.it_interval.tv_usec));
}

void stop_and_dump(const char* path) {
  itimerval t{};
  setitimer(ITIMER_PROF, &t, nullptr);
  std::FILE* f = std::fopen(path, "w");
  if (f == nullptr) { std::perror("open samples"); return; }
  for (const auto ip : g_samples) std::fprintf(f, "%lx\n", static_cast<unsigned long>(ip));
  if (g_overflow != 0) std::fprintf(f, "overflow\n");
  std::fclose(f);
  // 模块表：**没有它就认不出共享库里的样本**。这台机器没有 perf，而 addr2line
  // 只认主程序；libc/libstdc++ 的地址在它眼里全是 `??:0`——曾经因此把
  // "pcall 格 46% 的时间"整个看不见。symbolize.py 拿这份 maps 按模块分桶。
  std::string mp = std::string(path) + ".maps";
  std::FILE* m = std::fopen(mp.c_str(), "w");
  if (m != nullptr) {
    std::FILE* self = std::fopen("/proc/self/maps", "r");
    if (self != nullptr) {
      char buf[4096];
      std::size_t n = 0;
      while ((n = std::fread(buf, 1, sizeof buf, self)) > 0) std::fwrite(buf, 1, n, m);
      std::fclose(self);
    }
    std::fclose(m);
  }
  std::fprintf(stderr, "prof: %zu samples -> %s\n", g_samples.size(), path);
}
}  // namespace

int main(int argc, char** argv) {
  const char* out = nullptr;
  int first = 1;
  if (argc > 2 && std::strcmp(argv[1], "--samples") == 0) { out = argv[2]; first = 3; }
  else if (argc > 1 && std::strncmp(argv[1], "--samples=", 10) == 0) {
    out = argv[1] + 10;
    first = 2;
  }
  if (first >= argc) { std::fprintf(stderr, "usage: prof [--samples=f] file.lua\n"); return 2; }

  std::string src;
  {
    std::ifstream in(argv[first], std::ios::binary);
    if (!in) { std::perror(argv[first]); return 1; }
    src.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }

  start_sampling();

  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  ast::Arena arena;
  load::open(vm);
  libs::open(vm);

  parse::Parser::Options o;
  o.default_strict = false;   // 语料按参考写法（隐式全局合法）
  parse::Parser p(src, argv[first], arena, o);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    std::fprintf(stderr, "COMPILE ERROR: %s\n", chunk.error().body.c_str());
    return 1;
  }
  const int func = load::load_main(vm, p.take_proto());
  auto r = vm.try_call(func, 0, kMultRet);
  if (!r) {
    const Value& e = vm.s(static_cast<int>(r.error().value.raw()));
    std::fprintf(stderr, "ERROR: %s\n",
                 is_string(&e) ? std::string(vm.string_view_of(e)).c_str() : "<non-string>");
    if (out) stop_and_dump(out);
    return 1;
  }
  if (out) stop_and_dump(out);
  return 0;
}

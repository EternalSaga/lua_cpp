// vecmath_bench —— 装 `lua.vecmath` 跑一份 Lua 脚本的**测量装置**。
//
// 它不再承担"CLI 不装 vecmath"那个角色（2026-11-08 起 `luacpp` 自己在
// `run_state` 里装）。留着它是为了**稳定的测量壳**：同一份脚本用 `luacpp`
// 与它各跑一遍，差值就是 CLI 那一层的启动/REPL 开销。与 `ffi_bench` 同一档：
// **计时结果不进 ./test.sh**（会漂的判据比没有判据更糟）；但它的自测在闸里，
// 而且和 `luacpp` 各跑一遍——两条装配路径都要有网。
//
// 用法: vecmath_bench <脚本.lua>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

import lua.ast;
import lua.core;
import lua.gc;
import lua.libs;
import lua.load;
import lua.parse;
import lua.proto;
import lua.state;
import lua.vecmath;
import lua.vm;

using namespace lua;

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "用法: vecmath_bench <脚本.lua>\n");
    return 2;
  }
  std::ifstream in(argv[1], std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "vecmath_bench: 读不到 %s\n", argv[1]);
    return 2;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string src = ss.str();

  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  ast::Arena arena;
  load::open(vm);
  libs::open(vm);
  vecmath::open(vm);

  parse::Parser::Options o;
  parse::Parser p(src, "@vecmath_bench", arena, o);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    std::fprintf(stderr, "vecmath_bench: 编译错误 %s\n", chunk.error().body.c_str());
    return 1;
  }
  const int func = load::load_main(vm, p.take_proto());

  const auto t0 = std::chrono::steady_clock::now();
  auto r = vm.try_call(func, 0, state::kMultRet);
  const double dt =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  if (!r) {
    const Value& e = vm.s(static_cast<int>(r.error().value.raw()));
    std::fprintf(stderr, "vecmath_bench: 运行错误 %s\n",
                 is_string(&e) ? std::string(vm.string_view_of(e)).c_str()
                               : "<非字符串错误>");
    return 1;
  }
  // 耗时走 stderr：stdout 留给脚本自己的输出，方便与参考侧逐字节比。
  std::fprintf(stderr, "耗时 %.4f s\n", dt);
  return 0;
}

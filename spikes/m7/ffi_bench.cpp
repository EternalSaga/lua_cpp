// ffi_bench —— C++↔Lua 三个方向的单次成本（**测量装置，不是宿主**）。
//
// 它为什么单独一个可执行文件、而不是留在 `ffi_host` 的一个 `--bench` 分支里：
// `ffi_host` 是**宿主侧验收程序**，只许 `import lua.embed`（ADR-0015 决策 11），
// 而这里要直接拿 `VM` 搭一条回调桥（把 Lua 函数当参数收下来、循环调用 N 次），
// 那是解释器内部才有的形状。两者混在一个文件里，"窄接口够不够用"这条判据就
// 被一次 `import lua.state` 悄悄废掉了。
//
// hostsurface: exempt —— 本文件要直接拿 VM 搭回调桥（把 Lua 函数当参数收下来
//   循环调用 N 次），那是解释器内部才有的形状。它是**测量装置不是宿主**。
//   豁免写在文件里而不是检查工具的名单里，是为了让"谁被豁免了"grep 得出来。
//
// 回答的问题只有一个：脚本路径与加速通道的成本差多少（PLAN §6 的"1+N 不是
// 2N"那条结论的原始数据）。**不进 ./test.sh 的门槛**——它是秒级的墙钟测量，
// 机器上一有别的东西跑就会漂，而一条会漂的判据比没有判据更糟。
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

import lua.core;
import lua.err;
import lua.obj;
import lua.state;
import lua.gc;
import lua.load;
import lua.libs;
import lua.parse;
import lua.ast;
import lua.proto;
import lua.vm;
import lua.ffi;

using namespace lua;

static std::int64_t add(std::int64_t a, std::int64_t b) { return a + b; }

/// 宿主侧循环调用一个 Lua 函数 N 次。
/// **走值通道**（`try_call`）：本仓的规矩是 `Raise` 不上宿主的栈（决策 11），
/// 测量装置也不例外——何况这里一旦真的出错，"返回码非 0"比"异常飞出去"更好查。
static int c_call_n(state::VM& vm, int base, int narg) {
  if (narg < 2) return 0;
  const Value f = vm.s(base);
  const std::int64_t n = vm.s(base + 1).payload.i;
  for (std::int64_t i = 0; i < n; i++) {
    vm.ensure(base + 2);
    vm.s(base) = f;
    vm.top() = base + 1;
    if (!vm.try_call(base, 0, 0)) return 0;  // 出错就停，别把 1e6 次错误跑完
  }
  return 0;
}

static const char* kBench = R"LUA(
local N = 1000000
local body = function(x) return x end
local s = 0

local t0 = os.clock()
for i = 0, N - 1 do s = body(s) end
local d1 = (os.clock() - t0) / N * 1e9

local t1 = os.clock()
call_n(body, N)
local d2 = (os.clock() - t1) / N * 1e9

local t2 = os.clock()
for i = 0, N - 1 do s = add(s, 1) end
local d3 = (os.clock() - t2) / N * 1e9

print(string.format("lua->lua %6.1f ns   cpp->lua %6.1f ns   lua->cpp %6.1f ns",
                    d1, d2, d3))
)LUA";

int main() {
  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  ast::Arena arena;
  load::open(vm);
  libs::open(vm);
  ffi::Extern(vm, "add", &add);
  load::set_cfn(vm, "call_n", c_call_n);

  parse::Parser::Options o;
  parse::Parser p(kBench, "@ffi_bench", arena, o);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    std::fprintf(stderr, "ffi_bench: compile error: %s\n",
                 chunk.error().body.c_str());
    return 1;
  }
  const int func = load::load_main(vm, p.take_proto());
  auto r = vm.try_call(func, 0, state::kMultRet);
  if (!r) {
    const Value& e = vm.s(static_cast<int>(r.error().value.raw()));
    std::fprintf(stderr, "ffi_bench: error: %s\n",
                 is_string(&e) ? std::string(vm.string_view_of(e)).c_str()
                               : "<non-string error>");
    return 1;
  }
  return 0;
}

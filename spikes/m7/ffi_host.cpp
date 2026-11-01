// ffi_host —— M7 的**宿主侧验收程序**（不是引擎，不是 RGL）。
//
// 它扮演"嵌入本方言的游戏引擎"：装配 VM、按真实 C++ 签名注册几个 extern、
// 跑一段脚本，脚本自己用 assert 验语义。为什么先写宿主而不是先写库：
// FFI 的每一条性质（类型检查、错误文案、返回值落点、零拷贝参数）都只有在
// **宿主真实调用**的形状下才成立，内部单测很容易测到一半就自洽了。
//
// 运行：./build/ffi_host        退出码 0 = 全部断言通过。
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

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

// ---- 宿主函数：签名就是契约，没有栈协议、没有伪索引 ----
static std::int64_t add(std::int64_t a, std::int64_t b) { return a + b; }
static double scale(double x, double k) { return x * k; }
static bool is_positive(double x) { return x > 0; }
static bool flip(bool b) { return !b; }
static std::int64_t slen(std::string_view s) {
  return static_cast<std::int64_t>(s.size());
}
// 返回参数本身的视图：验证"结果写回 base 之前实参已经被读完"这条顺序。
static std::string_view greet(std::string_view who) { return who; }
static void poke(std::int64_t) {}

// ---- 方向对照用的最小回调桥（只在 --bench 下用）----------------------------
// 宿主侧循环调用一个 Lua 函数 N 次。它刻意**不是** M7 的 API（那是借用/回调
// 那一刀的事），只为回答一个问题：C++→Lua 与 Lua→C++ 的单次成本差多少。
static int c_call_n(state::VM& vm, int base, int narg) {
  if (narg < 2) return 0;
  const Value f = vm.s(base);
  const std::int64_t n = vm.s(base + 1).payload.i;
  for (std::int64_t i = 0; i < n; i++) {
    vm.ensure(base + 2);
    vm.s(base) = f;
    vm.top() = base + 1;
    vm.call(base, 0, 0);
  }
  return 0;
}

static const char* kScript = R"LUA(
assert(add(2, 3) == 5)
assert(scale(4, 2.5) == 10.0)
assert(is_positive(1) == true)
assert(is_positive(-1) == false)
assert(slen("hello") == 5)
assert(greet("world") == "world")
assert(poke(1) == nil)

-- 实参个数是契约的一部分：少传必须报错，不能静默补 nil
local ok, err = pcall(add, 1)
assert(not ok)
assert(string.find(err, "bad argument count", 0, true), err)

-- 类型检查：消息里必须同时有"第几个参数"和"要什么、给的是什么"
local ok2, err2 = pcall(add, 1, "x")
assert(not ok2)
assert(string.find(err2, "bad argument #2", 0, true), err2)
assert(string.find(err2, "integer expected, got string", 0, true), err2)

-- 非整值浮点不能冒充整数（参考 luaL_checkinteger 的规则）
local ok3 = pcall(add, 1, 1.5)
assert(not ok3)

-- boolean 严格：不接 Lua 的假值惯例（0/"" 在 Lua 里是真值，这里必须报错）
assert(flip(true) == false and flip(false) == true)
local ok4, err4 = pcall(flip, "yes")
assert(not ok4)
assert(string.find(err4, "boolean expected, got string", 0, true), err4)

print("ffi_host: ok")
)LUA";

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

static int run_chunk(state::VM& vm, ast::Arena& arena, const char* src,
                     const char* name) {
  parse::Parser::Options o;
  parse::Parser p(src, name, arena, o);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    std::fprintf(stderr, "ffi_host: compile error: %s\n",
                 chunk.error().body.c_str());
    return 1;
  }
  const int func = load::load_main(vm, p.take_proto());
  auto r = vm.try_call(func, 0, state::kMultRet);
  if (!r) {
    const Value& e = vm.s(static_cast<int>(r.error().value.raw()));
    std::fprintf(stderr, "ffi_host: error: %s\n",
                 is_string(&e) ? std::string(vm.string_view_of(e)).c_str()
                               : "<non-string error>");
    return 1;
  }
  return 0;
}

int main(int argc, char** argv) {
  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  ast::Arena arena;
  load::open(vm);
  libs::open(vm);

  ffi::Extern(vm, "add", &add);
  ffi::Extern(vm, "scale", &scale);
  ffi::Extern(vm, "is_positive", &is_positive);
  ffi::Extern(vm, "flip", &flip);
  ffi::Extern(vm, "slen", &slen);
  ffi::Extern(vm, "greet", &greet);
  ffi::Extern(vm, "poke", &poke);

  load::set_cfn(vm, "call_n", c_call_n);

  if (argc > 1 && std::string_view(argv[1]) == "--bench") {
    return run_chunk(vm, arena, kBench, "@ffi_bench");
  }
  return run_chunk(vm, arena, kScript, "@ffi_host");
}

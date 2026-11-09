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
// 回答两个问题：
//   ① 脚本路径与加速通道的成本差多少（PLAN §6 的"1+N 不是 2N"的原始数据）；
//   ② **跨界成本花在哪**：把"VM 的 C 调用机制 / thunk / 参数与返回值搬运"
//      拆成几格，避免拿一个总数去猜优化方向。
// **不进 ./test.sh 的门槛**——它是秒级的墙钟测量，机器上一有别的东西跑就会漂，
// 而一条会漂的判据比没有判据更糟。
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

// ---- 拆解用的 extern：每一格只多一个变量 ----
struct V3 {
  float x, y, z;
};
static void e_void() {}
static std::int64_t e_id(std::int64_t x) { return x; }
static std::int64_t e_id4(std::int64_t a, std::int64_t b, std::int64_t c,
                          std::int64_t d) {
  return a + b + c + d;
}
static V3 v3_new(double x, double y, double z) {
  return V3{static_cast<float>(x), static_cast<float>(y),
            static_cast<float>(z)};
}
static V3 e_v3(V3 a) { return a; }
static V3 e_v3add(V3 a, V3 b) { return V3{a.x + b.x, a.y + b.y, a.z + b.z}; }
static V3 e_madd(V3 a, V3 b, double k) {
  const float f = static_cast<float>(k);
  return V3{a.x + b.x * f, a.y + b.y * f, a.z + b.z * f};
}
// 纯 C 函数：只走 VM 的 C 调用机制，不经过 extern thunk。
static int c_plain(state::VM&, int, int) { return 0; }

/// 宿主侧循环调用一个 Lua 函数 N 次。
/// **走值通道**（`try_call`）：本仓的规矩是 `Raise` 不上宿主的栈（决策 11）——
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
local N = 2000000
local body = function(x) return x end
local lua0 = function() end
-- **全部先取进 local**：`vec3.add(...)` 这种写法每次调用还要一次全局/字段查找，
-- 那是 Lua 侧的钱，不是跨界的钱。测量装置必须把这两笔分开，否则会把"没写
-- local"记到 FFI 头上（实测差 ~4–5ns/次，nbody 上占 22%）。
local f_add, f_plain, f_void, f_id, f_id4 =
  add, plain, e_void, e_id, e_id4
local f_v3, f_v3add, f_madd, f_v3new = e_v3, e_v3add, e_madd, v3_new
local f_abs = math.abs
local s = 0

-- 基线：只有 for 循环本身
local t = os.clock()
for i = 0, N - 1 do end
local loop = (os.clock() - t) / N * 1e9

t = os.clock()
for i = 0, N - 1 do s = body(s) end
local d_lua1 = (os.clock() - t) / N * 1e9

t = os.clock()
for i = 0, N - 1 do lua0() end
local d_lua0 = (os.clock() - t) / N * 1e9

t = os.clock()
call_n(body, N)
local d_c2l = (os.clock() - t) / N * 1e9

t = os.clock()
for i = 0, N - 1 do s = f_add(s, 1) end
local d_add = (os.clock() - t) / N * 1e9

-- 同一格的两条路：全局查表 vs local。差值就是 Lua 侧的名字查找。
t = os.clock()
for i = 0, N - 1 do s = e_id(s) end
local d_id_glob = (os.clock() - t) / N * 1e9

-- 纯 C 函数：VM 调用机制的地板（无 thunk、无参数搬运）
t = os.clock()
for i = 0, N - 1 do f_plain() end
local d_plain = (os.clock() - t) / N * 1e9

t = os.clock()
for i = 0, N - 1 do f_void() end
local d_void = (os.clock() - t) / N * 1e9

t = os.clock()
for i = 0, N - 1 do s = f_id(s) end
local d_id = (os.clock() - t) / N * 1e9

-- 同形状的内建 C 函数：1 参 1 返，拿来跟 extern 比"thunk 到底贵不贵"。
t = os.clock()
for i = 0, N - 1 do s = f_abs(s) end
local d_abs = (os.clock() - t) / N * 1e9

t = os.clock()
for i = 0, N - 1 do s = f_id4(s, 1, 2, 3) end
local d_id4 = (os.clock() - t) / N * 1e9

local v = f_v3new(1, 2, 3)
t = os.clock()
for i = 0, N - 1 do v = f_v3(v) end
local d_v3 = (os.clock() - t) / N * 1e9

t = os.clock()
for i = 0, N - 1 do v = f_v3add(v, v) end
local d_v3add = (os.clock() - t) / N * 1e9

t = os.clock()
for i = 0, N - 1 do v = f_madd(v, v, 2.0) end
local d_madd = (os.clock() - t) / N * 1e9

local function row(name, ns) print(string.format("  %-22s %6.1f ns", name, ns)) end
print("原始三格（全部 local）：")
print(string.format("  lua->lua %6.1f ns   cpp->lua %6.1f ns   lua->cpp %6.1f ns",
                    d_lua1, d_c2l, d_add))
print("拆解（每格含 for 循环；基线 = 空循环）：")
row("empty for", loop)
row("lua fn 0 args", d_lua0)
row("lua fn 1 arg", d_lua1)
row("C fn (VM 地板)", d_plain)
row("C builtin math.abs", d_abs)
row("extern void()", d_void)
row("extern i64(i64) global", d_id_glob)
row("extern i64(i64) local", d_id)
row("extern i64(4x i64)", d_id4)
row("extern V3(V3)", d_v3)
row("extern V3(V3,V3)", d_v3add)
row("extern V3(V3,V3,f64)", d_madd)
)LUA";

int main() {
  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  ast::Arena arena;
  load::open(vm);
  libs::open(vm);
  ffi::Extern(vm, "add", &add);
  ffi::Extern(vm, "e_void", &e_void);
  ffi::Extern(vm, "e_id", &e_id);
  ffi::Extern(vm, "e_id4", &e_id4);
  ffi::Aggregate<V3>(vm, "V3")
      .Field<&V3::x>()
      .Field<&V3::y>()
      .Field<&V3::z>();
  ffi::Extern(vm, "v3_new", &v3_new);
  ffi::Extern(vm, "e_v3", &e_v3);
  ffi::Extern(vm, "e_v3add", &e_v3add);
  ffi::Extern(vm, "e_madd", &e_madd);
  load::set_cfn(vm, "plain", c_plain);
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

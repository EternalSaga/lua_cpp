// ecs_host —— M7「加速通道」的宿主验证（ADR-0015 决策 9）。
//
// 形状：Lua 做**编排**，C++ 做**批量**。每帧脚本只调几次 extern，每次调用在
// C++ 里把整个 EnTT view 跑完——跨界次数是 O(系统数)，不是 O(entity 数)。
//
// 这就是用户 2026-11-02 定的「先前者」：批量 kernel 由 C++ 写死，要改行为就改
// C++ 并重编插件（复用 ADR-0015 决策 7 的 .so 机制），不把表达式/闭包传进来。
//
// 构建（需要 vcpkg 的 entt；默认构建不依赖它）：
//   cmake -S . -B build-entt -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
//     -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLUACPP_WITH_ENTT=ON \
//     -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
//   cmake --build build-entt --target ecs_host
//   ./build-entt/ecs_host
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include <entt/entt.hpp>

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

// ---- 组件：纯数据（RGL 的 ECS 规范 5 同一条）----
struct Transform { float x, y, z; };
struct Velocity { float x, y, z; };
struct Lifetime { float left; };

// spike 用单例 registry：真实引擎里它是 World 对象，由宿主持有。这里刻意不
// 走全局单例 API——**FFI 本身不认识它**，函数只是普通 C++ 函数。
static entt::registry g_reg;

static std::int64_t spawn(std::int64_t n) {
  for (std::int64_t i = 0; i < n; i++) {
    const auto e = g_reg.create();
    g_reg.emplace<Transform>(e, Transform{0.f, 0.f, 0.f});
    g_reg.emplace<Velocity>(e, Velocity{1.f, 2.f, 3.f});
    g_reg.emplace<Lifetime>(e, Lifetime{3.f});
  }
  return n;
}

// 加速通道的核心：一个函数、一次跨界、view 里跑完。
static void integrate(double dt) {
  const auto f = static_cast<float>(dt);
  g_reg.view<Transform, const Velocity>().each(
      [f](Transform& t, const Velocity& v) {
        t.x += v.x * f;
        t.y += v.y * f;
        t.z += v.z * f;
      });
}

// 结构性修改不能在遍历里做：先收集、后销毁（S4/S9 的标准解法）。
static void expire(double dt) {
  const auto f = static_cast<float>(dt);
  std::vector<entt::entity> dead;
  g_reg.view<Lifetime>().each([f, &dead](entt::entity e, Lifetime& l) {
    if ((l.left -= f) <= 0.f) dead.push_back(e);
  });
  g_reg.destroy(dead.begin(), dead.end());
}

static std::int64_t alive() {
  return static_cast<std::int64_t>(g_reg.storage<Transform>().size());
}

// 失败判据用：累计位移。用 double 累加，避免 10^4 个 float 的舍入把断言带偏。
static double sum_x() {
  double s = 0.0;
  g_reg.view<Transform>().each([&s](const Transform& t) { s += t.x; });
  return s;
}

static const char* kScript = R"LUA(
local N = 10000
assert(spawn(N) == N)
assert(alive() == N)
assert(sum_x() == 0.0)

local frames = 60
local t0 = os.clock()
for f = 1, frames do
  integrate(0.016)   -- 一次跨界：C++ 里遍历 N 个 entity
  expire(0.016)      -- 一次跨界：同样是 C++
end
local ms = (os.clock() - t0) / frames * 1000

assert(alive() == N)                         -- lifetime 3s，0.96s 内不该死
local expect = N * 1.0 * 0.016 * frames      -- vx = 1
assert(math.abs(sum_x() - expect) < 1.0, sum_x())

-- 再跑 200 帧（3.2s）⇒ 全部过期
for f = 1, 200 do integrate(0.016); expire(0.016) end
assert(alive() == 0, alive())

print(string.format("ecs_host: %d entities, %.3f ms/frame (integrate+expire, 2 crossings)",
                    N, ms))
)LUA";

int main() {
  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  ast::Arena arena;
  load::open(vm);
  libs::open(vm);

  ffi::Extern(vm, "spawn", &spawn);
  ffi::Extern(vm, "integrate", &integrate);
  ffi::Extern(vm, "expire", &expire);
  ffi::Extern(vm, "alive", &alive);
  ffi::Extern(vm, "sum_x", &sum_x);

  parse::Parser::Options o;
  parse::Parser p(kScript, "@ecs_host", arena, o);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    std::fprintf(stderr, "ecs_host: compile error: %s\n",
                 chunk.error().body.c_str());
    return 1;
  }
  const int func = load::load_main(vm, p.take_proto());
  auto r = vm.try_call(func, 0, state::kMultRet);
  if (!r) {
    const Value& e = vm.s(static_cast<int>(r.error().value.raw()));
    std::fprintf(stderr, "ecs_host: error: %s\n",
                 is_string(&e) ? std::string(vm.string_view_of(e)).c_str()
                               : "<non-string error>");
    return 1;
  }
  return 0;
}

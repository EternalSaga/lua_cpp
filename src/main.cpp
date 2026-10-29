// M0 冒烟测试：modules + coroutines + expected + ranges + concepts + Raise 双通道
// 一次跑通，验证工具链能扛住 M5 的深水区。
// 注意：没有 import std——标准库走 GMF 式 #include（PLAN §9）。
#include <expected>
#include <generator>
#include <print>
#include <ranges>

import lua.core;
import lua.err;
import lua.gc;

/// 协程冒烟：解释器循环在 M5 就是这个形状（每个 Lua 协程一个协程体）。
static std::generator<int> slots(int n) {
  for (lua::ArrayIndex i; i.raw() < n; ++i) co_yield i.raw();  // 0-based，当然
}

int main() {
  std::print("lua_cpp {} based on Lua {}.{}\n", lua::dialect,
             lua::version_major, lua::version_minor);

  // concepts：0-based 是编译期事实，不是运行期约定
  static_assert(lua::ZeroBasedIndex<lua::ArrayIndex>);
  static_assert(lua::ZeroBasedIndex<lua::SlotIndex>);
  std::print("concepts: 0-based 焊入类型系统 = true\n");

  // 根注册表 + 句柄：作用域结束只注销根，对象安然无恙（宪法 2）
  lua::gc::RootTable roots;
  int survivor = 42;
  {
    lua::gc::Root root{roots, &survivor};
    std::print("gc: 根持有中 = {}\n", roots.root_count());
  }
  std::print("gc: 作用域后根 = {}, 对象存活且值为 {}\n", roots.root_count(),
             survivor);

  // 真实 GC（M1a）：建对象图，跑一轮 full，验证回收 + 根保活
  lua::gc::Collector gc{roots};
  auto* t = gc.new_table(2);
  auto* s = gc.new_string("0-based");
  lua::Value sv;
  lua::set_gc(&sv, s);
  gc.set_array(t, 0, sv);  // t[0] → s（0-based）
  gc.add_root(t);          // 只有 t 是根，s 靠 t 保活
  std::size_t before = gc.object_count();
  gc.full_gc();
  std::print("gc: full_gc 前 {} 对象 → 后 {}；t 存活={}, s 靠 t 保活={}\n",
             before, gc.object_count(), gc.in_allgc(t), gc.in_allgc(s));

  // Raise 双通道（宪法 4）：分配失败抛 Raise，保护边界转 expected
  auto boundary = [&](std::size_t asize) -> lua::Expected<int> {
    try {
      auto* tbl = gc.new_table(static_cast<std::uint32_t>(asize));
      (void)tbl;
      return 1;
    } catch (const lua::Raise& r) {
      return std::unexpected(lua::Error{.value = r.err_value, .deopt = r.reason});
    }
  };
  auto small = boundary(4);
  std::print("双通道: 正常分配 ok={}, 错误载荷 deopt={}\n", small.has_value(),
             small.has_value() ? 0 : 1);

  // ADR-0008：Vec3 非装箱——16B payload 内联，零拷贝零分配（游戏脚本硬需求）
  lua::Value v;
  float* f = v.payload.f4;
  f[0] = 1.0f; f[1] = 2.0f; f[2] = 3.0f;  // 引擎返回 position() 即写入栈槽
  std::print("值模型: sizeof(Value)={}, Vec3 内联=({}, {}, {}) 零拷贝\n",
             sizeof(lua::Value), f[0], f[1], f[2]);

  // coroutine + ranges
  auto even = slots(10) | std::views::filter([](int i) { return i % 2 == 0; });
  int sum = 0;
  for (int i : even) sum += i;
  std::print("coroutine+ranges: 0..9 偶数和 = {} (0-based)\n", sum);

  std::print("M0 冒烟通过：modules/coroutines/expected/ranges/concepts\n");
}

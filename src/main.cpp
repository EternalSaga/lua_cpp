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

  // expected：分配失败是值
  lua::gc::Heap heap(64);
  auto ok = heap.allocate(48);
  auto oom = heap.allocate(48);
  std::print("expected: 首次分配 ok={}, 二次分配 OOM 传播={}\n", ok.has_value(),
             oom.has_value() ? false
                             : oom.error() == lua::gc::GcError::OutOfMemory);

  // 根句柄：作用域结束只注销根，对象安然无恙（宪法 2）
  int survivor = 42;
  {
    lua::gc::Root root{heap, &survivor};
    std::print("gc: 根持有中 = {}\n", heap.root_count());
  }
  std::print("gc: 作用域后根 = {}, 对象存活且值为 {}\n", heap.root_count(),
             survivor);

  // Raise 双通道（宪法 4）：构造函数后门——分配失败直接抛，不污染签名
  struct GcLikeObject {  // 模拟 M1 的 Table::create：要么构造成功，要么 Raise
    explicit GcLikeObject(lua::gc::Heap& h, std::size_t n) {
      if (auto ok = h.allocate(n); !ok)
        throw lua::Raise{lua::SlotIndex{0}};  // 真实场景：先压错误值再抛
    }
  };
  auto boundary = [&](std::size_t n) -> lua::Expected<int> {  // 唯一转换点
    try {
      GcLikeObject obj(heap, n);
      (void)obj;
      return 1;
    } catch (const lua::Raise& r) {
      return std::unexpected(lua::Error{.value = r.err_value, .deopt = r.reason});
    }
  };
  auto deep_ok = boundary(8);
  auto deep_oom = boundary(4096);
  std::print("双通道: 正常路径={}, Raise→expected 边界转换={}\n",
             deep_ok.has_value(), !deep_oom.has_value());

  // ADR-0008：Vec3 非装箱——16B payload 内联，零拷贝零分配（游戏脚本硬需求）
  lua::Value v;
  v.tag = lua::Type::Float4;
  auto* f = reinterpret_cast<float*>(&v.payload);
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

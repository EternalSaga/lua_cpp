// multivm_host —— 同一 OS 线程里两台 `embed::State` 互不干扰。
//
// 这条网钉的是 "Collector::ctx 而不是线程局 current_vm"：两台 VM 各自有
// 独立的 globals / 类型注册 / GC 根 / 错误通道；A 报错、A 的 collectgarbage、
// A 的 table 句柄都不能影响 B。
#include <cstdint>
#include <cstdio>
#include <string>

import lua.embed;

using namespace lua;

#define CHECK(x)                                                      \
  do {                                                                \
    if (!(x)) {                                                       \
      std::fprintf(stderr, "multivm_host: FAIL %s:%d: %s\n", __FILE__, \
                   __LINE__, #x);                                      \
      return 1;                                                       \
    }                                                                 \
  } while (0)

int main() {
  embed::State a;
  embed::State b;

  CHECK(a.run("return 1 + 1", "@a1").ok);
  CHECK(b.run("return 20 + 22", "@b1").ok);
  CHECK(a.idle() == b.idle());

  // A 的错误不能串到 B：如果 error_fn 还在用线程局单例，B 的路径会被 A 顶掉。
  const auto ea = a.run("error('a-boom')", "@a_err");
  CHECK(!ea.ok);
  CHECK(ea.message.find("a-boom") != std::string::npos);
  CHECK(b.run("return 'b-ok'", "@b2").ok);
  CHECK(a.run("return 'a-ok'", "@a2").ok);

  // 各自的 GC 根：A 的表在 B 的 collectgarbage 里也必须活着。
  auto ra = a.run_values("return { who = 'A' }", "@a_table");
  auto rb = b.run_values("return { who = 'B' }", "@b_table");
  CHECK(ra.outcome.ok && rb.outcome.ok);
  auto ta = ra.values[0].as_table();
  auto tb = rb.values[0].as_table();
  CHECK(ta.has_value() && tb.has_value());
  CHECK(ta->get("who").as_string().value_or("") == "A");
  CHECK(tb->get("who").as_string().value_or("") == "B");

  CHECK(b.run("collectgarbage('collect')", "@b_gc").ok);
  CHECK(ta->get("who").as_string().value_or("") == "A");
  CHECK(a.run("collectgarbage('collect')", "@a_gc").ok);
  CHECK(tb->get("who").as_string().value_or("") == "B");
  CHECK(ta->get("who").as_string().value_or("") == "A");

  CHECK(a.idle() == b.idle());
  std::puts("multivm_host: OK");
  return 0;
}

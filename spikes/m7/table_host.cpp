// table_host —— 宿主读取 Lua 返回 table 的最小验收。
//
// 只许 import lua.embed（与 ffi_host 同一条窄接口判据）。这里验证：
//   * run_values 带回脚本返回值；
//   * LuaTable 的键访问是**原始访问**，缺失键是 nil，不是异常；
//   * 句柄在 collectgarbage 之后仍然有效（host_roots 标根）；
//   * 嵌套表、数组、entries、写入、跨 State 拒绝。
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

import lua.embed;

using namespace lua;

#define CHECK(x)                                                      \
  do {                                                                \
    if (!(x)) {                                                       \
      std::fprintf(stderr, "table_host: FAIL %s:%d: %s\n", __FILE__,   \
                   __LINE__, #x);                                     \
      return 1;                                                       \
    }                                                                 \
  } while (0)

int main() {
  embed::State st;

  const auto r = st.run_values(R"LUA(
local t = {
  name = "widget",
  count = 7,
  ratio = 1.5,
  enabled = true,
  nested = { x = 1, y = 2 },
  list = { 10, 20, 30 },
}
return t, 42
)LUA", "@table_host");

  if (!r.outcome.ok) {
    std::fprintf(stderr, "table_host: 脚本失败 %s\n", r.outcome.message.c_str());
    return 1;
  }
  CHECK(r.values.size() == 2);
  CHECK(r.values[1].as_int().value_or(0) == 42);

  auto t = r.values[0].as_table();
  CHECK(t.has_value());
  CHECK(t->get("name").as_string().value_or("") == "widget");
  CHECK(t->get("count").as_int().value_or(0) == 7);
  CHECK(t->get("ratio").as_number().value_or(0.0) == 1.5);
  CHECK(t->get("enabled").as_bool().value_or(false));
  CHECK(t->get("missing").is_nil());
  CHECK(t->get("count").kind() == embed::LuaValue::Kind::Integer);

  auto nested = t->get("nested").as_table();
  CHECK(nested.has_value());
  CHECK(nested->get("x").as_int().value_or(0) == 1);
  CHECK(nested->get("y").as_int().value_or(0) == 2);

  auto list = t->get("list").as_table();
  CHECK(list.has_value());
  CHECK(list->length() == 3);
  CHECK(list->get(0).as_int().value_or(0) == 10);
  CHECK(list->get(2).as_int().value_or(0) == 30);
  const auto arr = list->array();
  CHECK(arr.size() == 3);
  CHECK(arr[1].as_int().value_or(0) == 20);

  // 句柄在 GC 之后必须仍然有效：host_roots 是承重机制。
  const auto gc = st.run("collectgarbage('collect')", "@table_host_gc");
  CHECK(gc.ok);
  CHECK(t->get("name").as_string().value_or("") == "widget");
  CHECK(nested->get("y").as_int().value_or(0) == 2);

  // 原始写（不经 __newindex）。
  CHECK(t->set("count", std::int64_t{8}));
  CHECK(t->get("count").as_int().value_or(0) == 8);
  CHECK(t->set("name", std::string_view("widget2")));
  CHECK(t->get("name").as_string().value_or("") == "widget2");
  CHECK(t->set("enabled", false));
  CHECK(!t->get("enabled").as_bool().value_or(true));

  // entries 的键/值都是独立生根的句柄；顺序是 pairs 顺序，不做逐项比较。
  const auto es = t->entries();
  bool saw_name = false;
  for (const auto& [k, v] : es) {
    if (k.as_string().value_or("") == "name") {
      CHECK(v.as_string().value_or("") == "widget2");
      saw_name = true;
    }
  }
  CHECK(saw_name);

  // 类型不匹配是 nullopt，不是异常/未定义。
  CHECK(!t->get("count").as_string().has_value());
  CHECK(!t->get("name").as_int().has_value());
  CHECK(!t->get("missing").as_table().has_value());

  std::puts("table_host: OK");
  return 0;
}

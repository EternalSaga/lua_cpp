// lua.data_embed 单元测试：纯数据值树 ↔ VM 值的显式深拷贝桥（正反用例）。
#include <cstdint>
#include <optional>
#include <print>
#include <string>
#include <string_view>

import lua.data;
import lua.data_embed;
import lua.embed;

static int g_total = 0, g_passed = 0;
#define CHECK(name, cond)                                             \
  do {                                                                \
    ++g_total;                                                        \
    if (cond) {                                                       \
      ++g_passed;                                                     \
      std::print("  PASS {}\n", name);                                \
    } else {                                                          \
      std::print("  FAIL {}\n", name);                                \
    }                                                                 \
  } while (0)

using namespace lua::data;

int main() {
  std::print("== lua.data bridge ==\n");

  lua::embed::State state;
  auto result = state.run_values(R"LUA(
    return {
      "a", 2,
      flag = true,
      ratio = 1.5,
      nested = { x = 7 },
      [true] = "bool-key",
    }
  )LUA", "@bridge_src");
  CHECK("DB1 Lua 脚本返回表", result.outcome.ok && !result.values.empty());
  auto converted = from_embed(result.values[0]);
  CHECK("DB1 from_embed 成功", converted.has_value());
  if (converted) {
    const Table* t = converted->as_table().value_or(nullptr);
    CHECK("DB1 桥保留数组/映射/键类型",
          t && t->array_size() == 2 &&
          t->array()[0].as_string().value_or("") == "a" &&
          t->array()[1].as_integer().value_or(0) == 2 &&
          t->get("flag").as_bool().value_or(false) &&
          t->get("ratio").as_number().value_or(0.0) == 1.5 &&
          t->get("nested").as_table().value_or(nullptr)
                  ->get("x").as_integer().value_or(0) == 7 &&
          t->get(Key{true}).as_string().value_or("") == "bool-key");
    auto back = to_embed(state, *converted);
    CHECK("DB1 to_embed 成功", back.has_value());
    if (back) {
      auto t2 = back->as_table();
      bool nested_ok = false;
      if (t2) {
        auto n2 = t2->get("nested").as_table();
        nested_ok = n2 && n2->get("x").as_int().value_or(0) == 7;
      }
      CHECK("DB1 回到 VM 后字段一致",
            t2 && t2->get("flag").as_bool().value_or(false) &&
            t2->get("ratio").as_number().value_or(0.0) == 1.5 &&
            nested_ok &&
            t2->get(0).as_string().value_or("") == "a" &&
            t2->get(1).as_int().value_or(0) == 2);
    }
  }

  auto bad_fn = state.run_values("return { ok = 1, f = function() end }",
                                 "@bridge_fn");
  CHECK("DB1 函数值在 VM 侧可取出",
        bad_fn.outcome.ok && !bad_fn.values.empty());
  auto rejected = from_embed(bad_fn.values[0]);
  CHECK("DB1 from_embed 拒绝函数并点名路径",
        !rejected && rejected.error().path.find("f") != std::string::npos &&
        rejected.error().message.find("function") != std::string::npos);

  auto bad_nested = state.run_values(
      "return { ok = 1, nested = { deep = function() end } }", "@bridge_nested");
  CHECK("DB1 嵌套函数在 VM 侧可取出",
        bad_nested.outcome.ok && !bad_nested.values.empty());
  auto rejected_nested = from_embed(bad_nested.values[0]);
  CHECK("DB1 from_embed 嵌套函数点名深路径",
        !rejected_nested &&
        rejected_nested.error().path.find("nested.deep") != std::string::npos);

  auto bad_key = state.new_table();
  CHECK("DB1 VM 表构造", bad_key.valid());
  if (bad_key.valid()) {
    // 嵌套表作为键：VM 允许，但数据键模型拒绝。
    auto inner = state.new_table();
    if (inner.valid())
      CHECK("DB1 表键写入", bad_key.set(inner.value(), state.new_int(1)));
    auto key_rejected = from_embed(bad_key.value());
    CHECK("DB1 from_embed 拒绝 table 键",
          !key_rejected &&
          key_rejected.error().message.find("scalar keys") != std::string::npos);
  }

  // 反向：数据标量（含 nil / 数值区分）与表。
  auto int_embed = to_embed(state, Value::integer(42));
  auto num_embed = to_embed(state, Value::number(2.5));
  auto str_embed = to_embed(state, Value::string("hi"));
  auto bool_embed = to_embed(state, Value::boolean(true));
  auto nil_embed = to_embed(state, Value::nil());
  CHECK("DB1 to_embed 标量齐全",
        int_embed && int_embed->as_int().value_or(0) == 42 &&
        num_embed && num_embed->as_number().value_or(0.0) == 2.5 &&
        str_embed && str_embed->as_string().value_or("") == "hi" &&
        bool_embed && bool_embed->as_bool().value_or(false) &&
        nil_embed && nil_embed->is_nil());

  DataError err;
  auto parsed = parse_data_source(
      "return { list = { 1, 2 }, flag = false, [1.5] = \"half\" }",
      "@bridge_data");
  CHECK("DB1 数据表解析", parsed.has_value());
  if (parsed) {
    auto embed = to_embed(state, *parsed);
    CHECK("DB1 to_embed 嵌套表", embed.has_value());
    if (embed) {
      auto t = embed->as_table();
      auto list = t ? t->get("list").as_table() : std::nullopt;
      CHECK("DB1 to_embed 表内容",
            t && list && list->get(0).as_int().value_or(0) == 1 &&
            list->get(1).as_int().value_or(0) == 2 &&
            !t->get("flag").as_bool().value_or(true) &&
            t->get(1.5).as_string().value_or("") == "half");
    }
  }
  (void)err;

  std::print("== lua.data bridge: {}/{} ==\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}

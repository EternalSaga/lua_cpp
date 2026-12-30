// lua.data 单元测试：纯数据值树 / 反序列化 / 修改 / 规范化序列化 / 上限 /
// 拒绝用例 / 与 lua.embed 的显式深拷贝桥（docs/规范-数据表序列化与修改.md §1/§7/§8）。
#include <cmath>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

import lua.data;
import lua.header;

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

static bool parse_ok(std::string_view src, Value& out,
                     const ParseLimits& limits = {}) {
  auto parsed = parse_data_source(src, "@test", limits);
  if (!parsed) return false;
  out = std::move(*parsed);
  return true;
}

static bool parse_fail(std::string_view src, DataError& err,
                       const ParseLimits& limits = {}) {
  auto parsed = parse_data_source(src, "@test", limits);
  if (parsed) return false;
  err = std::move(parsed.error());
  return true;
}

static std::string emit_or_empty(const Value& v, const EmitOptions& opt = {}) {
  auto text = emit_data_source(v, opt);
  return text ? *text : std::string{};
}

int main() {
  std::print("== lua.data ==\n");

  // D1: 基本解析 + 顶层形态（return / 裸值）+ 注释 + 尾逗号/分号 + 混合表
  {
    Value root;
    const bool ok = parse_ok(R"LUA(
-- line comment
return {
  "first"; -- 行注释
  2,
  name = "widget",
  ["a.b"] = true,
  nested = { { x = 1, y = 2 }, [true] = "yes", [1.5] = "half" },
}
--[[ block comment ]]
)LUA", root);
    CHECK("D1 解析混合表", ok && root.is_table());
    const Table* t = root.is_table() ? root.as_table().value_or(nullptr) : nullptr;
    CHECK("D1 数组部分保序", t && t->array_size() == 2 &&
          t->array()[0].as_string().value_or("") == "first" &&
          t->array()[1].as_integer().value_or(0) == 2);
    CHECK("D1 字符串键映射", t && t->find("name") &&
          t->get("name").as_string().value_or("") == "widget" &&
          t->get("a.b").as_bool().value_or(false));
    const Value* nested_value = t ? t->find("nested") : nullptr;
    const Table* nested =
        nested_value ? nested_value->as_table().value_or(nullptr) : nullptr;
    CHECK("D1 嵌套表 + 布尔/浮点键",
          nested && nested->array_size() == 1 &&
          nested->get(true).as_string().value_or("") == "yes" &&
          nested->get(Key::number(1.5).value_or(Key{0}))
                  .as_string()
                  .value_or("") == "half");
    const Table* inner =
        (nested && !nested->array().empty())
            ? nested->array()[0].as_table().value_or(nullptr)
            : nullptr;
    CHECK("D1 嵌套数组元素", inner && inner->get("x").as_integer().value_or(0) == 1 &&
          inner->get("y").as_integer().value_or(0) == 2);

    Value bare;
    CHECK("D1 裸数据值也可解析", parse_ok("  42  ", bare) &&
          bare.is_integer() && bare.as_integer().value_or(0) == 42);
  }

  // D2: 空表、首次写入形态、数组/映射可区分
  {
    Value empty_v;
    CHECK("D2 {} 解析为空表", parse_ok("{}", empty_v));
    const Table* e = empty_v.as_table().value_or(nullptr);
    CHECK("D2 空表可读作空数组/空映射",
          e && e->length() == 0 && e->size() == 0 && e->array_size() == 0 &&
          e->map_size() == 0 && e->entries().empty());
    CHECK("D2 空表规范写成 {}", emit_or_empty(empty_v) == "return {}\n");
    EmitOptions no_ret;
    no_ret.include_return = false;
    CHECK("D2 include_return=false", emit_or_empty(empty_v, no_ret) == "{}\n");

    Table arr;
    arr.append(Value::integer(1));
    arr.add(Value::integer(2));
    CHECK("D2 首次 append 决定数组形态",
          arr.array_size() == 2 && arr.map_size() == 0);

    Value original = Value::table(arr);
    Value copied = original;
    copied.as_table().value_or(nullptr)->append(Value::integer(3));
    CHECK("D2 值树拷贝相互独立",
          original.as_table().value_or(nullptr)->array_size() == 2 &&
          copied.as_table().value_or(nullptr)->array_size() == 3);

    Table map;
    map.set("k", Value::integer(1));
    CHECK("D2 首次 set 决定映射形态",
          map.array_size() == 0 && map.map_size() == 1);
    Table int_map;
    int_map.set(0, Value::integer(9));
    CHECK("D2 显式整数键写映射（不自动 append）",
          int_map.array_size() == 0 && int_map.map_size() == 1 &&
          int_map.get(0).as_integer().value_or(0) == 9);

    Value explicit_int;
    Table append_collision;
    append_collision.set(1, Value::integer(9));
    append_collision.append(Value::integer(5));
    append_collision.append(Value::integer(6));
    CHECK("D2 append 撞显式整数键时覆盖（后写胜）",
          append_collision.array_size() == 2 &&
          append_collision.map_size() == 0 &&
          append_collision.array()[0].as_integer().value_or(0) == 5 &&
          append_collision.array()[1].as_integer().value_or(0) == 6);

    CHECK("D2 位置元素与显式键可区分",
          parse_ok("{ 1, [1] = 2 }", explicit_int));
    const Table* ei = explicit_int.as_table().value_or(nullptr);
    CHECK("D2 显式 [1] 留在映射，数组长度仍 1",
          ei && ei->array_size() == 1 && ei->map_size() == 1 &&
          ei->array()[0].as_integer().value_or(0) == 1 &&
          ei->get(1).as_integer().value_or(0) == 2);
  }

  // D3: 重复键策略（后写覆盖）+ 往返
  {
    Value dup;
    CHECK("D3 重复显式键后写覆盖", parse_ok("{ a = 1, a = 2 }", dup));
    CHECK("D3 映射只留一个 a=2", dup.is_table() &&
          dup.as_table().value_or(nullptr)->get("a").as_integer().value_or(0) == 2 &&
          dup.as_table().value_or(nullptr)->map_size() == 1);
    Value dup_array;
    CHECK("D3 数组后写覆盖位置元素", parse_ok("{ 1, [0] = 2 }", dup_array));
    CHECK("D3 位置元素被覆盖", dup_array.is_table() &&
          dup_array.as_table().value_or(nullptr)->array_size() == 1 &&
          dup_array.as_table().value_or(nullptr)->array()[0].as_integer().value_or(0) == 2);
    Value overwrite_by_pos;
    CHECK("D3 后写位置元素覆盖显式整数键",
          parse_ok("{ [0] = 1, 2 }", overwrite_by_pos));
    CHECK("D3 结果为数组 2", overwrite_by_pos.is_table() &&
          overwrite_by_pos.as_table().value_or(nullptr)->array_size() == 1 &&
          overwrite_by_pos.as_table().value_or(nullptr)->map_size() == 0 &&
          overwrite_by_pos.as_table().value_or(nullptr)->array()[0].as_integer().value_or(0) == 2);

    Value complex;
    const std::string src = R"LUA(return {
  "a",
  2,
  nil,
  flag = true,
  ratio = 0.125,
  text = "line\nquote\"slash\\tab\t",
  nested = { x = -9223372036854775808, y = 9223372036854775807 },
  [false] = "no",
})LUA";
    CHECK("D3 混合表解析", parse_ok(src, complex));
    auto once = emit_data_source(complex);
    CHECK("D3 写出成功", once.has_value());
    Value reparsed;
    CHECK("D3 写出可再解析", once &&
          parse_ok(*once, reparsed) && reparsed == complex);
  }

  // D4: 转义、长串、Unicode/控制字符
  {
    Value strings;
    const std::string src =
        "return { \"\\x41\\u{e9}\\123\\z  \\nnext\\\"\", [[\nlong\n"
        "line]], 'single\\'quote', [=[nested]=], }\n";
    CHECK("D4 转义/长串解析", parse_ok(src, strings));
    const Table* t = strings.as_table().value_or(nullptr);
    CHECK("D4 短串转义结果", t &&
          t->array()[0].as_string().value_or("") == "A\xc3\xa9{\nnext\"");
    CHECK("D4 长串首换行省略", t &&
          t->array()[1].as_string().value_or("") == "long\nline");
    CHECK("D4 单引号/长括号级别", t &&
          t->array()[2].as_string().value_or("") == "single'quote" &&
          t->array()[3].as_string().value_or("") == "nested");

    Value control;
    CHECK("D4 控制字符与 UTF-8",
          parse_ok("return { \"a\\000b\\001\\127\\t\\r\\n\\\\\\\"\", "
                   "\"\xe4\xb8\xad\xe6\x96\x87\" }",
                   control));
    auto text = emit_data_source(control);
    CHECK("D4 固定转义输出", text &&
          text->find("a\\000b\\001\\127\\t\\r\\n\\\\\\\"") != std::string::npos &&
          text->find("\xe4\xb8\xad\xe6\x96\x87") != std::string::npos);
    Value back;
    CHECK("D4 控制字符往返", text && parse_ok(*text, back) && back == control);
  }

  // D5: 数字最短往返、整数/浮点区分、-0.0、NaN/Inf 拒绝
  {
    Value nums;
    CHECK("D5 数字解析",
          parse_ok("return { 1, 1.0, -0.0, 1e3, 0x10, 0x1p3, "
                   "-9223372036854775808, 9223372036854775807, "
                   "0.3333333333333333 }",
                   nums));
    const Table* t = nums.as_table().value_or(nullptr);
    CHECK("D5 整数/浮点 tag 分开",
          t && t->array()[0].is_integer() && t->array()[1].is_number() &&
          t->array()[4].is_integer() && t->array()[5].is_number());
    CHECK("D5 整数极值", t &&
          t->array()[6].as_integer().value_or(0) ==
              std::numeric_limits<std::int64_t>::min() &&
          t->array()[7].as_integer().value_or(0) ==
              std::numeric_limits<std::int64_t>::max());
    CHECK("D5 -0.0 保符号", t &&
          t->array()[2].as_number().has_value() &&
          std::signbit(t->array()[2].as_number().value_or(0.0)));
    auto text = emit_data_source(nums);
    CHECK("D5 数字写出成功", text.has_value());
    CHECK("D5 整数不带小数点 / -0.0 / 最短往返",
          text && text->find("1,\n") != std::string::npos &&
          text->find("1.0,\n") != std::string::npos &&
          text->find("-0.0,\n") != std::string::npos &&
          text->find("0.3333333333333333") != std::string::npos);
    Value back;
    CHECK("D5 数字往返语义相等", text && parse_ok(*text, back) &&
          back == nums &&
          std::signbit(back.as_table().value_or(nullptr)
                           ->array()[2]
                           .as_number()
                           .value_or(0.0)));

    Value nan_v;
    CHECK("D5 NaN 值默认可持有但序列化拒绝",
          !emit_data_source(Value::number(std::nan(""))).has_value());
    Value inf_v = Value::string("x");
    EmitOptions allow_nf;
    allow_nf.allow_non_finite = true;
    auto nf = emit_data_source(Value::number(HUGE_VAL), allow_nf);
    CHECK("D5 allow_non_finite 显式选项", nf && *nf == "return inf\n");
    (void)nan_v;
    (void)inf_v;
    auto nan_key = Key::number(std::nan(""));
    CHECK("D5 NaN 不可作键", !nan_key.has_value());
  }

  // D6: 确定性 / sort_keys / 选项
  {
    Value v;
    CHECK("D6 字典序输入", parse_ok(
        "return { z = 1, a = { b = 2, aa = 3 }, [10] = 4, [2] = 5, "
        "[true] = 6, [false] = 7, [1.5] = 8, \"str\" }",
        v));
    auto a = emit_data_source(v);
    auto b = emit_data_source(v);
    CHECK("D6 同值同选项逐字节相同", a && b && *a == *b);
    EmitOptions sorted;
    sorted.sort_keys = true;
    auto s1 = emit_data_source(v, sorted);
    auto s2 = emit_data_source(v, sorted);
    CHECK("D6 sort_keys 稳定且可区分", s1 && s2 && *s1 == *s2 && *s1 != *a);
    Value rep;
    CHECK("D6 sort_keys 后语义仍相等", s1 && parse_ok(*s1, rep) && rep == v);
    // 一次解析排序输出后的条目顺序必须稳定按类型+值排序。
    const Table* st = rep.as_table().value_or(nullptr);
    bool order_ok = st != nullptr;
    if (st) {
      const auto& es = st->entries();
      for (std::size_t i = 1; i < es.size(); ++i) {
        const Key& prev = es[i - 1].key;
        const Key& cur = es[i].key;
        // 布尔 < 整数 < 浮点 < 字符串；同类型按值。
        auto rank = [](const Key& k) {
          switch (k.kind()) {
            case Key::Kind::Boolean: return 0;
            case Key::Kind::Integer: return 1;
            case Key::Kind::Number: return 2;
            case Key::Kind::String: return 3;
          }
          return 4;
        };
        if (rank(prev) > rank(cur)) order_ok = false;
        if (prev.is_string() && cur.is_string() &&
            prev.string_value() > cur.string_value())
          order_ok = false;
      }
    }
    CHECK("D6 sort_keys 输出条目有序", order_ok);

    EmitOptions no_newline;
    no_newline.trailing_newline = false;
    auto nn = emit_data_source(Value::integer(1), no_newline);
    CHECK("D6 trailing_newline=false", nn && *nn == "return 1");
    EmitOptions bare;
    bare.include_return = false;
    auto bare_text = emit_data_source(Value::integer(1), bare);
    CHECK("D6 include_return=false 标量", bare_text && *bare_text == "1\n");
    // 无尾随空白。
    auto text = emit_data_source(v);
    bool no_trailing_ws = text.has_value();
    if (text) {
      for (std::size_t i = 0; i < text->size(); ++i) {
        if ((*text)[i] == '\n' && i > 0) {
          if ((*text)[i - 1] == ' ' || (*text)[i - 1] == '\t')
            no_trailing_ws = false;
        }
      }
    }
    CHECK("D6 无尾随空白 / LF", no_trailing_ws &&
          text && text->find('\r') == std::string::npos);
  }

  // D7: 修改 API：set/erase/append/insert/erase_array 与失败不变
  {
    Value root;
    CHECK("D7 准备根表", parse_ok(
        "return { name = \"n\", list = { 10, 20 }, obj = { x = 1 } }",
        root));
    const Value before = root;
    CHECK("D7 Table::set 覆盖/新增",
          parse_ok("return { a = 1 }", root) &&
          root.as_table().value_or(nullptr)->set("a", Value::integer(2))
              .set("b", Value::string("x")).get("a").as_integer().value_or(0) == 2 &&
          root.as_table().value_or(nullptr)->get("b").as_string().value_or("") == "x");
    root = before;

    // append / insert / erase_array
    Table* t = root.as_table().value_or(nullptr);
    Value* list_value = t ? t->find("list") : nullptr;
    Table* list = list_value ? list_value->as_table().value_or(nullptr)
                             : nullptr;
    CHECK("D7 append", list && &list->append(Value::integer(30)) == list &&
          list->array_size() == 3 &&
          list->array()[2].as_integer().value_or(0) == 30);
    const Value list_before_bad_insert = list ? list->array()[0] : Value{};
    auto bad_insert = list ? list->insert(99, Value::integer(1))
                           : std::expected<void, DataError>{};
    CHECK("D7 insert 越界失败且树不变",
          !bad_insert && list && list->array_size() == 3 &&
          list->array()[0] == list_before_bad_insert);
    auto good_insert = list ? list->insert(1, Value::integer(15))
                            : std::expected<void, DataError>{};
    CHECK("D7 insert 成功保序", good_insert && list &&
          list->array_size() == 4 &&
          list->array()[1].as_integer().value_or(0) == 15 &&
          list->array()[2].as_integer().value_or(0) == 20);
    auto bad_erase = list ? list->erase_array(99)
                          : std::expected<Value, DataError>{};
    CHECK("D7 erase_array 越界失败且树不变",
          !bad_erase && list && list->array_size() == 4);
    auto good_erase = list ? list->erase_array(0)
                           : std::expected<Value, DataError>{};
    CHECK("D7 erase_array 成功返回旧值",
          good_erase && good_erase->as_integer().value_or(0) == 10 &&
          list && list->array_size() == 3 &&
          list->array()[0].as_integer().value_or(0) == 15);
    // insert 撞映射整数键：先造 map[int] 在边界
    Table conflict;
    conflict.set(0, Value::integer(1));  // map key 0 (array empty)
    // 先把 map key 0 移到边界 0：array 为空，map 有 key 0；append 会自动覆盖。
    Table conflict2;
    conflict2.append(Value::integer(1));  // array size 1
    conflict2.set(1, Value::integer(2));  // map key 1 (boundary)
    const Value conflict_before = Value::table(conflict2);
    auto conflict_insert = conflict2.insert(0, Value::integer(9));
    CHECK("D7 insert 撞显式整数键失败且树不变",
          !conflict_insert && conflict2.array_size() == 1 &&
          conflict2.map_size() == 1 &&
          conflict2.get(1).as_integer().value_or(0) == 2 &&
          Value::table(conflict2) == conflict_before);

    // erase 缺键：用独立表做精确的"失败不变"断言。
    Value stable;
    CHECK("D7 独立表用于失败不变",
          parse_ok("return { a = 1 }", stable));
    const Value stable_before = stable;
    auto e_missing = stable.as_table().value_or(nullptr)->erase("missing");
    CHECK("D7 缺键 erase 失败且根不变", !e_missing && stable == stable_before);
    auto e_ok = stable.as_table().value_or(nullptr)->erase("a");
    CHECK("D7 erase 成功", e_ok && e_ok->as_integer().value_or(0) == 1 &&
          stable.as_table().value_or(nullptr)->map_size() == 0);
    (void)before;
  }

  // D8: 路径读写/类型读取/失败原子性
  {
    Value root;
    CHECK("D8 准备路径测试", parse_ok(
        "return { config = { name = \"old\", count = 1, list = { 10, 20 } } }",
        root));
    Value before = root;
    CHECK("D8 类型化读取", get_string(root, {"config", "name"}).value_or("") == "old" &&
          get_integer(root, {"config", "count"}).value_or(0) == 1 &&
          get_integer(root, {"config", "list", 1}).value_or(0) == 20);
    auto bad_type = get_string(root, {"config", "count"});
    CHECK("D8 类型不符错误点名路径",
          !bad_type && bad_type.error().path == "$.config.count" &&
          bad_type.error().message.find("expected string") != std::string::npos &&
          bad_type.error().message.find("$.config.count") != std::string::npos);
    auto bad_missing = get_integer(root, {"config", "missing"});
    CHECK("D8 缺键错误点名路径",
          !bad_missing && bad_missing.error().code == DataError::Code::Missing &&
          bad_missing.error().path == "$.config.missing");

    auto set_ok = set_path(root, {"config", "name"}, Value::string("new"));
    CHECK("D8 set_path 成功",
          set_ok && get_string(root, {"config", "name"}).value_or("") == "new");
    auto set_new = set_path(root, {"config", "extra"}, Value::integer(7));
    CHECK("D8 set_path 新增键", set_new &&
          get_integer(root, {"config", "extra"}).value_or(0) == 7);

    // 失败：中间节点缺失 / 非表 / 数组写；根必须不变
    Value snapshot = root;
    auto failed1 = set_path(root, {"config", "nope", "x"}, Value::integer(1));
    CHECK("D8 set_path 中间缺键失败且根不变", !failed1 && root == snapshot);
    auto failed2 = set_path(root, {"config", "count", "x"}, Value::integer(1));
    CHECK("D8 set_path 中间非表失败且根不变", !failed2 && root == snapshot);
    auto failed3 = erase_path(root, {"config", "nope"});
    CHECK("D8 erase_path 缺键失败且根不变", !failed3 && root == snapshot);
    auto failed4 = set_path(root, {"config", "list", 9}, Value::integer(1));
    CHECK("D8 set_path 新整数键写映射（不越界失败）", failed4.has_value());

    // 根替换
    Value root2 = root;
    auto replaced = set_path(root2, {}, Value::integer(5));
    CHECK("D8 空路径替换根", replaced && root2.is_integer() &&
          root2.as_integer().value_or(0) == 5);

    // 数组 erase_path 左移、erase_path 根禁止
    Value arr;
    CHECK("D8 路径数组准备", parse_ok("return { 1, 2, 3 }", arr));
    auto removed = erase_path(arr, {1});
    CHECK("D8 erase_path 整数删数组元素",
          removed && removed->as_integer().value_or(0) == 2 &&
          arr.as_table().value_or(nullptr)->array_size() == 2 &&
          arr.as_table().value_or(nullptr)->array()[1].as_integer().value_or(0) == 3);
    auto root_erase = erase_path(arr, {});
    CHECK("D8 erase_path 空路径拒绝", !root_erase);
  }

  // D9: 拒绝非法数据源码（带位置/原因）
  {
    struct Bad {
      const char* name;
      const char* src;
      const char* reason_part;
    };
    const Bad cases[] = {
        {"D9 function 字面量", "return function() end", "function"},
        {"D9 函数调用标识符", "return { f() }", "identifier"},
        {"D9 运算符表达式", "return 1 + 2", "unexpected token"},
        {"D9 变量引用", "return x", "identifier"},
        {"D9 字段引用", "return t.x", "identifier"},
        {"D9 vararg", "return ...", "unexpected"},
        {"D9 语句", "if true then end", "statements"},
        {"D9 local 语句", "local x = 1", "statements"},
        {"D9 顶层多余值", "return 1, 2", "unexpected token"},
        {"D9 return 无值", "return", "expected a data value"},
        {"D9 空源码", "   -- only comment\n", "expected a data value"},
        {"D9 nil 键", "return { [nil] = 1 }", "nil"},
        {"D9 table 键", "return { [{}] = 1 }", "scalar"},
        {"D9 坏转义", "return \"\\q\"", "invalid escape"},
        {"D9 未闭合短串", "return \"abc", "unfinished string"},
        {"D9 未闭合长串", "return [[abc", "unfinished long string"},
        {"D9 malformed number", "return 1e", "malformed number"},
        {"D9 非有限数", "return 1e999", "not finite"},
        {"D9 括号内逗号错", "return { 1 2 }", "expected ','"},
        {"D9 未闭合表", "return { 1, 2", "missing '}'"},
    };
    for (const Bad& item : cases) {
      DataError err;
      const bool failed = parse_fail(item.src, err);
      const bool ok = failed && err.line >= 0 && err.column >= 0 &&
                      err.message.find(item.reason_part) != std::string::npos &&
                      err.message.find("@test:") != std::string::npos;
      CHECK(item.name, ok);
    }
    DataError line_err;
    const bool line_ok = parse_fail("return {\n  f()\n}", line_err) &&
                         line_err.line == 1 && line_err.column == 2 &&
                         line_err.message.find("@test:1:2:") != std::string::npos;
    CHECK("D9 错误位置 0-based 行/列", line_ok);
  }

  // D10: 解析上限
  {
    DataError e1;
    ParseLimits lim1;
    lim1.max_source_bytes = 8;
    CHECK("D10 源码字节上限",
          parse_fail("return { 123456789 }", e1, lim1) &&
          e1.code == DataError::Code::Limit &&
          e1.message.find("max_source_bytes") != std::string::npos);

    DataError e2;
    ParseLimits lim2;
    lim2.max_depth = 2;
    CHECK("D10 嵌套深度上限",
          parse_fail("return { { { 1 } } }", e2, lim2) &&
          e2.code == DataError::Code::Limit &&
          e2.message.find("max_depth") != std::string::npos);

    DataError e3;
    ParseLimits lim3;
    lim3.max_entries = 2;
    CHECK("D10 总条目上限",
          parse_fail("return { 1, 2, 3 }", e3, lim3) &&
          e3.code == DataError::Code::Limit &&
          e3.message.find("max_entries") != std::string::npos);
    Value within;
    CHECK("D10 条目数到上限内可过",
          parse_ok("return { 1, 2 }", within, lim3) &&
          within.is_table() &&
          within.as_table().value_or(nullptr)->length() == 2);

    DataError e4;
    ParseLimits lim4;
    lim4.max_string_bytes = 3;
    CHECK("D10 字符串上限",
          parse_fail("return \"abcd\"", e4, lim4) &&
          e4.code == DataError::Code::Limit &&
          e4.message.find("max_string_bytes") != std::string::npos);

    // 超过默认上限的嵌套要报 Limit（不是栈溢出）；用 200 层留出变异后仍可解析
    // 的余量，避免负对照变成一次栈溢出崩溃而不是断言失败。
    std::string deep;
    deep.reserve(1024);
    deep += "return ";
    for (int i = 0; i < 200; ++i) deep += '{';
    for (int i = 0; i < 200; ++i) deep += '}';
    DataError e5;
    CHECK("D10 深嵌套被上限挡住",
          parse_fail(deep, e5) && e5.code == DataError::Code::Limit);
  }

  // D11: RGL 项目配置形状：解析 → 改字段 → 写出 → 再解析语义相等
  {
    const std::string project_src = R"LUA(-- project.lua
return {
    format = "rgl.project.v1",
    id = "old-id",
    name = "Old Name",
    entry_scene = "main",
    scenes = {
        { id = "main", label = "主场景", kind = "exterior" },
    },
}
)LUA";
    Value project;
    CHECK("D12 项目配置解析", parse_ok(project_src, project));
    CHECK("D12 改 id/name 与场景标签",
          set_path(project, {"id"}, Value::string("new-id")).has_value() &&
          set_path(project, {"name"}, Value::string("New Name")).has_value() &&
          set_path(project, {"scenes", 0, "label"}, Value::string("场景")).has_value());
    auto text = emit_data_source(project);
    CHECK("D12 规范化写出", text.has_value() && *text == R"LUA(return {
    format = "rgl.project.v1",
    id = "new-id",
    name = "New Name",
    entry_scene = "main",
    scenes = {
        {
            id = "main",
            label = "场景",
            kind = "exterior",
        },
    },
}
)LUA");
    Value reread;
    CHECK("D12 写出再解析相等", text && parse_ok(*text, reread) &&
          reread == project &&
          get_string(reread, {"scenes", 0, "label"}).value_or("") == "场景");
  }

  // H1: lua.header 基本解析：连续 `--!` 行、任意顺序、BOM/shebang/空白/CRLF
  {
    namespace hdr = lua::header;
    auto a = hdr::parse("--!role sidecar asset\n--!strict\n");
    CHECK("H1 角色与严格指令任意顺序",
          a && a->strict == hdr::StrictDirective::Strict &&
          a->roles.size() == 2 && a->roles[0] == "sidecar" &&
          a->roles[1] == "asset");
    auto b = hdr::parse(
        "\xEF\xBB\xBF#!/usr/bin/env lua\r\n"
        "  --!strict  \r\n"
        "\t--!role sidecar asset-2_x\r\n"
        "-- ordinary comment\n"
        "--!role ignored\n");
    CHECK("H1 BOM/shebang/空白/CRLF + 遇普通注释即停",
          b && b->strict == hdr::StrictDirective::Strict &&
          b->roles.size() == 2 && b->roles[0] == "sidecar" &&
          b->roles[1] == "asset-2_x");
    auto c = hdr::parse("--!compat\n");
    CHECK("H1 compat 指令",
          c && c->strict == hdr::StrictDirective::Compat && c->roles.empty());
    auto d = hdr::parse("--!compat\n--!strict\n");
    CHECK("H1 strict 不被 compat 放宽",
          d && d->strict == hdr::StrictDirective::Strict);
  }

  // H2: 扫描边界（正文/空行/普通注释不参与）
  {
    namespace hdr = lua::header;
    auto empty = hdr::parse("");
    CHECK("H2 空源无头",
          empty && empty->strict == hdr::StrictDirective::Unspecified &&
          empty->roles.empty());
    auto mid = hdr::parse("local x = 1\n--!strict\n--!role a\n");
    CHECK("H2 正文中间的 --! 不被误认",
          mid && mid->strict == hdr::StrictDirective::Unspecified &&
          mid->roles.empty());
    auto blank = hdr::parse("\n--!strict\n");
    CHECK("H2 空行截断扫描（不连续即停）",
          blank && blank->strict == hdr::StrictDirective::Unspecified);
    auto comment = hdr::parse("-- normal\n--!strict\n");
    CHECK("H2 普通注释行截断扫描",
          comment && comment->strict == hdr::StrictDirective::Unspecified);
  }

  // H3: 语法错误（未知指令/空 role/重复/非法字符），行号 0-based
  {
    namespace hdr = lua::header;
    auto unknown = hdr::parse("--!rloe sidecar\n");
    CHECK("H3 未知指令报错",
          !unknown && unknown.error().line == 0 &&
          unknown.error().message.find("--!rloe") != std::string::npos);
    auto empty_role = hdr::parse("--!role\n");
    CHECK("H3 裸 --!role 报错",
          !empty_role && empty_role.error().line == 0 &&
          empty_role.error().message.find("--!role") != std::string::npos);
    auto dup_decl = hdr::parse("--!role a\n--!role b\n");
    CHECK("H3 跨行重复 --!role 报错",
          !dup_decl && dup_decl.error().line == 1 &&
          dup_decl.error().message.find("duplicate") != std::string::npos);
    auto dup_tok = hdr::parse("--!role a a\n");
    CHECK("H3 同行重复 role 词报错",
          !dup_tok && dup_tok.error().line == 0 &&
          dup_tok.error().message.find("duplicate") != std::string::npos);
    auto bad_char = hdr::parse("--!role Sidecar\n");
    CHECK("H3 role 非法字符报错",
          !bad_char && bad_char.error().line == 0 &&
          bad_char.error().message.find("invalid role token") !=
              std::string::npos);
    auto shebang_err = hdr::parse("#!/usr/bin/lua\n--!role\n");
    CHECK("H3 行号计入 shebang 行",
          !shebang_err && shebang_err.error().line == 1);
    auto strict_arg = hdr::parse("--!strict extra\n");
    CHECK("H3 strict 不接受参数", !strict_arg && strict_arg.error().line == 0);
  }

  // H4: 规范化写出与 roundtrip
  {
    namespace hdr = lua::header;
    hdr::Header none{};
    CHECK("H4 空头写出空串", hdr::emit(none).empty());
    hdr::Header h;
    h.strict = hdr::StrictDirective::Strict;
    h.roles = {"sidecar", "asset"};
    const std::string text = hdr::emit(h);
    CHECK("H4 规范化写出顺序与格式",
          text == "--!strict\n--!role sidecar asset\n");
    auto reparsed = hdr::parse(text);
    CHECK("H4 emit→parse roundtrip",
          reparsed && reparsed->strict == hdr::StrictDirective::Strict &&
          reparsed->roles == h.roles && hdr::emit(*reparsed) == text);
    hdr::Header compat;
    compat.strict = hdr::StrictDirective::Compat;
    CHECK("H4 compat 写出", hdr::emit(compat) == "--!compat\n");
    hdr::Header roles_only;
    roles_only.roles = {"data"};
    CHECK("H4 仅 role 写出", hdr::emit(roles_only) == "--!role data\n");
  }

  // H5: lua.data 解析读取/校验文件头（复用 lua.header::parse）
  {
    namespace hdr = lua::header;
    hdr::Header seen;
    ParseOptions opts;
    opts.out_header = &seen;
    auto parsed = parse_data_source(
        "--!strict\n--!role sidecar asset\nreturn { id = \"x\" }\n",
        "@data_hdr", opts);
    CHECK("H5 数据解析返回完整 Header 与值",
          parsed && parsed->as_table().has_value() &&
          parsed->as_table().value_or(nullptr)->get("id").as_string() ==
              "x" &&
          seen.strict == hdr::StrictDirective::Strict &&
          seen.roles == (std::vector<std::string>{"sidecar", "asset"}));

    ParseOptions bad_opts;
    auto bad = parse_data_source("--!rloe sidecar\nreturn 1\n",
                                 "@data_bad_hdr", bad_opts);
    CHECK("H5 坏文件头在值解析前拒绝（0-based 行号）",
          !bad && bad.error().code == DataError::Code::Syntax &&
          bad.error().line == 0 &&
          bad.error().message.find("--!rloe") != std::string::npos);

    ParseOptions policy_opts;
    policy_opts.header_policy = [](const hdr::Header& h)
        -> std::optional<std::string> {
      if (h.roles.empty() || h.roles[0] != "sidecar")
        return std::string("missing role 'sidecar'");
      return std::nullopt;
    };
    // 正文故意语法不完整：策略必须先拒绝，而不是让值解析器报语法错
    auto denied = parse_data_source("--!role data\nreturn { broken = ",
                                    "@data_denied", policy_opts);
    CHECK("H5 头策略拒绝先于值解析且原因保留",
          !denied && denied.error().code == DataError::Code::Rejected &&
          denied.error().message.find("missing role 'sidecar'") !=
              std::string::npos);
    auto allowed = parse_data_source(
        "--!role sidecar asset\nreturn 5\n", "@data_allowed", policy_opts);
    CHECK("H5 头策略放行", allowed && allowed->as_integer().value_or(0) == 5);
  }

  // H6: emit_data_source 规范化写出文件头 + 解析 roundtrip
  {
    namespace hdr = lua::header;
    auto value = parse_data_source("return { id = \"x\", n = 2 }\n");
    CHECK("H6 基础值解析", value.has_value());
    hdr::Header h;
    h.strict = hdr::StrictDirective::Strict;
    h.roles = {"sidecar", "asset"};
    EmitOptions eo;
    eo.header = h;
    auto text = emit_data_source(*value, eo);
    CHECK("H6 写出先输出规范化头",
          text &&
          text->starts_with("--!strict\n--!role sidecar asset\nreturn {") &&
          !text->starts_with("--!strict\n--!role sidecar asset\n--!strict"));
    hdr::Header reread_hdr;
    ParseOptions ropts;
    ropts.out_header = &reread_hdr;
    auto reread = parse_data_source(*text, "@data_rt", ropts);
    auto retext = reread ? emit_data_source(*reread, eo)
                         : std::expected<std::string, DataError>{};
    CHECK("H6 头+值导出再解析相等",
          reread && *reread == *value &&
          reread_hdr.strict == h.strict && reread_hdr.roles == h.roles &&
          text && retext && *retext == *text);
    EmitOptions empty_hdr;
    empty_hdr.header = hdr::Header{};
    auto plain = emit_data_source(*value);
    auto empty_out = emit_data_source(*value, empty_hdr);
    CHECK("H6 空 Header 写出不插入头",
          plain && empty_out && *empty_out == *plain);
  }

  std::print("== lua.data: {}/{} ==\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}

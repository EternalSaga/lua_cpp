// lua.data_embed —— 纯数据值树与 VM 值之间的显式深拷贝桥。
//
// `lua.data` 自己不 import `lua.embed`（编辑器/工具不需要建 VM 也能用）；
// 这里把两个方向的可选桥放在单独模块，避免把 VM 生命周期拖进数据模型。
//
// 两条硬边界：
//   * 只复制标量与 table；函数/userdata/线程/外部对象返回错误并点名路径，
//     不静默丢字段；
//   * 每次转换都是一次性值拷贝，不跨 State 共享句柄。
module;
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

export module lua.data_embed;

import lua.data;
import lua.embed;

export namespace lua::data {

/// 从 VM 根句柄深拷贝出纯数据值树（不依赖 State 析构后的句柄寿命）。
std::expected<Value, DataError> from_embed(const embed::LuaValue& value);

/// 把纯数据值树深拷贝进指定 State（返回已生根的 LuaValue）。
std::expected<embed::LuaValue, DataError> to_embed(embed::State& state,
                                                   const Value& value);

namespace detail {

inline constexpr std::size_t kBridgeMaxDepth = 256;

std::expected<Key, DataError> key_from_embed(const embed::LuaValue& key,
                                             std::string_view path,
                                             std::size_t array_length,
                                             bool& is_array_entry) {
  is_array_entry = false;
  const std::string label =
      path.empty() ? std::string("$") : std::string(path);
  switch (key.kind()) {
    case embed::LuaValue::Kind::Boolean:
      return Key{key.as_bool().value_or(false)};
    case embed::LuaValue::Kind::Integer: {
      const std::int64_t index = key.as_int().value_or(0);
      if (index >= 0 &&
          static_cast<std::size_t>(index) < array_length) {
        is_array_entry = true;
        return Key{std::int64_t{0}};  // 调用方会跳过数组部分条目
      }
      return Key{index};
    }
    case embed::LuaValue::Kind::Number: {
      auto made = Key::number(key.as_number().value_or(0.0));
      if (!made)
        return std::unexpected(make_value_error(
            DataError::Code::Rejected, label,
            "cannot convert a NaN table key from Lua"));
      return *made;
    }
    case embed::LuaValue::Kind::String:
      return Key{key.as_string().value_or(std::string{})};
    case embed::LuaValue::Kind::Nil:
      return std::unexpected(make_value_error(
          DataError::Code::Rejected, label,
          "table key cannot be nil"));
    case embed::LuaValue::Kind::Table:
      return std::unexpected(make_value_error(
          DataError::Code::Rejected, label,
          "table key cannot be a table (only scalar keys are representable)"));
    case embed::LuaValue::Kind::Function:
      return std::unexpected(make_value_error(
          DataError::Code::Rejected, label,
          "function cannot be used as a data table key"));
    case embed::LuaValue::Kind::Other:
      return std::unexpected(make_value_error(
          DataError::Code::Rejected, label,
          "userdata/thread/external value cannot be used as a data table key"));
  }
  return std::unexpected(make_value_error(
      DataError::Code::Rejected, label, "unsupported table key kind"));
}

std::expected<Value, DataError> from_embed_value(const embed::LuaValue& value,
                                                 std::string_view path,
                                                 std::size_t depth) {
  const std::string label =
      path.empty() ? std::string("$") : std::string(path);
  using Kind = embed::LuaValue::Kind;
  switch (value.kind()) {
    case Kind::Nil:
      return Value::nil();
    case Kind::Boolean:
      return Value::boolean(value.as_bool().value_or(false));
    case Kind::Integer:
      return Value::integer(value.as_int().value_or(0));
    case Kind::Number:
      return Value::number(value.as_number().value_or(0.0));
    case Kind::String:
      return Value::string(value.as_string().value_or(std::string{}));
    case Kind::Table: {
      if (depth > kBridgeMaxDepth)
        return std::unexpected(make_value_error(
            DataError::Code::Limit, label,
            "from_embed nesting depth exceeds " +
                std::to_string(kBridgeMaxDepth)));
      auto table = value.as_table();
      if (!table)
        return std::unexpected(make_value_error(
            DataError::Code::Type, label,
            "value is not a Lua table"));
      Table out;
      const std::size_t len = table->length();
      for (std::size_t i = 0; i < len; ++i) {
        const std::string child = child_path_index(label, i);
        auto converted = from_embed_value(
            table->get(static_cast<std::int64_t>(i)), child, depth + 1);
        if (!converted)
          return std::unexpected(std::move(converted.error()));
        out.append(std::move(*converted));
      }
      const auto pairs = table->entries();
      for (const auto& [key, item] : pairs) {
        bool is_array_entry = false;
        auto data_key = key_from_embed(key, label, len, is_array_entry);
        if (!data_key)
          return std::unexpected(std::move(data_key.error()));
        if (is_array_entry) continue;
        const std::string key_label = detail::key_path_label(*data_key);
        const std::string child =
            data_key->is_string()
                ? child_path_string(label, key_label)
                : (label + "[" + key_label + "]");
        auto converted =
            from_embed_value(item, child, depth + 1);
        if (!converted)
          return std::unexpected(std::move(converted.error()));
        // `Table::set` 对非数组范围的整数键写入映射；数组范围条目已跳过。
        out.set(*data_key, std::move(*converted));
      }
      return Value::table(std::move(out));
    }
    case Kind::Function:
      return std::unexpected(make_value_error(
          DataError::Code::Rejected, label,
          "function values cannot be converted to data values"));
    case Kind::Other:
      return std::unexpected(make_value_error(
          DataError::Code::Rejected, label,
          "userdata/thread/external values cannot be converted to data values"));
  }
  return std::unexpected(make_value_error(
      DataError::Code::Rejected, label, "unsupported Lua value kind"));
}

std::expected<embed::LuaValue, DataError> scalar_to_embed(
    embed::State& state, const Value& value, std::string_view path) {
  const std::string label =
      path.empty() ? std::string("$") : std::string(path);
  auto check_kind = [&](embed::LuaValue made,
                        embed::LuaValue::Kind want) -> std::expected<embed::LuaValue, DataError> {
    if (made.kind() != want)
      return std::unexpected(make_value_error(
          DataError::Code::Rejected, label,
          "failed to create Lua value (out of memory?)"));
    return made;
  };
  switch (value.kind()) {
    case ValueKind::Nil:
      return embed::LuaValue{};
    case ValueKind::Bool:
      return check_kind(state.new_bool(value.as_bool().value_or(false)),
                        embed::LuaValue::Kind::Boolean);
    case ValueKind::Integer:
      return check_kind(
          state.new_int(value.as_integer().value_or(0)),
          embed::LuaValue::Kind::Integer);
    case ValueKind::Number:
      return check_kind(
          state.new_number(value.as_number().value_or(0.0)),
          embed::LuaValue::Kind::Number);
    case ValueKind::String:
      return check_kind(
          state.new_string(value.as_string().value_or(std::string_view{})),
          embed::LuaValue::Kind::String);
    case ValueKind::Table:
      break;
  }
  return std::unexpected(make_value_error(
      DataError::Code::Type, label, "not a scalar value"));
}

std::expected<embed::LuaValue, DataError> to_embed_value(
    embed::State& state, const Value& value, std::string_view path,
    std::size_t depth) {
  const std::string label =
      path.empty() ? std::string("$") : std::string(path);
  if (!value.is_table())
    return scalar_to_embed(state, value, label);
  if (depth > kBridgeMaxDepth)
    return std::unexpected(make_value_error(
        DataError::Code::Limit, label,
        "to_embed nesting depth exceeds " + std::to_string(kBridgeMaxDepth)));
  const Table* table = value.as_table().value_or(nullptr);
  if (table == nullptr)
    return std::unexpected(make_value_error(
        DataError::Code::Type, label, "value is not a data table"));
  embed::LuaTable lua_table = state.new_table();
  if (!lua_table.valid())
    return std::unexpected(make_value_error(
        DataError::Code::Rejected, label,
        "failed to create Lua table (out of memory?)"));
  for (std::size_t i = 0; i < table->array().size(); ++i) {
    const std::string child = child_path_index(label, i);
    auto item = to_embed_value(state, table->array()[i], child, depth + 1);
    if (!item) return std::unexpected(std::move(item.error()));
    if (!lua_table.set(static_cast<std::int64_t>(i), *item))
      return std::unexpected(make_value_error(
          DataError::Code::Rejected, child,
          "failed to set Lua table array element"));
  }
  for (const auto& entry : table->entries()) {
    const std::string key_label = detail::key_path_label(entry.key);
    const std::string child =
        entry.key.is_string()
            ? child_path_string(label, key_label)
            : (label + "[" + key_label + "]");
    std::expected<embed::LuaValue, DataError> lua_key =
        std::unexpected(make_value_error(
            DataError::Code::Type, child, "unsupported table key"));
    switch (entry.key.kind()) {
      case Key::Kind::Boolean:
        lua_key = scalar_to_embed(
            state, Value::boolean(entry.key.boolean_value()), child);
        break;
      case Key::Kind::Integer:
        lua_key = scalar_to_embed(
            state, Value::integer(entry.key.integer_value()), child);
        break;
      case Key::Kind::Number:
        lua_key = scalar_to_embed(
            state, Value::number(entry.key.number_value()), child);
        break;
      case Key::Kind::String:
        lua_key = scalar_to_embed(
            state, Value::string(entry.key.string_value()), child);
        break;
    }
    if (!lua_key) return std::unexpected(std::move(lua_key.error()));
    auto item = to_embed_value(state, entry.value, child, depth + 1);
    if (!item) return std::unexpected(std::move(item.error()));
    if (!lua_table.set(*lua_key, *item))
      return std::unexpected(make_value_error(
          DataError::Code::Rejected, child,
          "failed to set Lua table entry"));
  }
  return lua_table.value();
}

}  // namespace detail

std::expected<Value, DataError> from_embed(const embed::LuaValue& value) {
  return detail::from_embed_value(value, "$", 0);
}

std::expected<embed::LuaValue, DataError> to_embed(embed::State& state,
                                                   const Value& value) {
  return detail::to_embed_value(state, value, "$", 0);
}

}  // namespace lua::data

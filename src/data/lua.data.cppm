// lua.data —— 宿主侧纯数据 table 的值模型、源码反序列化、修改与规范化序列化。
//
// 这份模块**不依赖 lua.embed / lua.state / lua.gc / lua.vm**：它服务编辑器与
// 配置读写工具，不需要创建 VM。语义规格见 `docs/需求-table序列化与修改.md`。
//
// 边界（都是需求里的硬约束）：
//   * 只接受 Lua 数据字面量；函数、调用、运算符、变量、语句一律报错（带 0-based
//     行/列与原因），不执行、不装载、不访问文件系统；
//   * 值树自持数据，可拷贝/移动/比较；数组部分与显式映射部分分开保存
//     （数组保序、映射保插入序，`entries()` / `array()` 分别可见）；
//   * 修改失败不留下半修改状态（先校验再落盘）；
//   * 序列化是确定性的：固定 4 空格缩进、LF、无尾随空白、默认文件末尾换行；
//     数字用最短往返十进制，浮点补 `.0` 与整数区分，字符串固定转义；
//   * 解析有显式上限（源码字节 / 嵌套深度 / 总条目 / 字符串字节），超限点名。
module;
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

export module lua.data;

import lua.num;
import lua.header;

export namespace lua::data {

/// 数据值的六种形态。整数与浮点分开：roundtrip 必须保住 1 / 1.0 / -0.0。
enum class ValueKind : std::uint8_t { Nil, Bool, Integer, Number, String, Table };

/// 错误类别（只用于归因与测试；message 本身已经可读且带位置/路径）。
struct DataError {
  enum class Code : std::uint8_t {
    Syntax,
    Rejected,
    Limit,
    Type,
    Missing,
    Conflict,
    Emit,
  };
  Code code = Code::Syntax;
  std::string message;  ///< 完整可读消息（解析：chunk:line:col: reason；值树：at 'path': reason）
  std::int64_t line = -1;   ///< 解析错误的 0-based 行；非解析错误 = -1
  std::int64_t column = -1; ///< 解析错误的 0-based 列；非解析错误 = -1
  std::string path;         ///< 值树/序列化错误路径（如 `$.scenes[0].label`）
};

class Table;
class Value;

/// 表键：标量键（布尔 / 整数 / 浮点 / 字符串）。nil、NaN 与 table 不可作键。
///
/// 构造函数刻意显式：`Table::set` 同时有 string/int/Key 重载，隐式转换会让
/// `"k"` 在 `string_view` 与 `Key` 之间两义（与 CallArg 的 `"x"`→bool 同类）。
class Key {
 public:
  enum class Kind : std::uint8_t { Boolean, Integer, Number, String };

  explicit Key(bool v);
  explicit Key(std::int64_t v);
  explicit Key(int v);
  explicit Key(std::string_view v);
  explicit Key(const char* v);
  explicit Key(std::string v);

  /// 浮点键：NaN 不能作键（返回可归因错误）；±Inf 可保存但默认序列化拒绝。
  static std::expected<Key, DataError> number(double v);

  Kind kind() const;
  bool is_boolean() const;
  bool is_integer() const;
  bool is_number() const;
  bool is_string() const;
  bool boolean_value() const;
  std::int64_t integer_value() const;
  double number_value() const;
  std::string_view string_value() const;

  bool operator==(const Key& other) const;

 private:
  Kind kind_;
  bool bool_ = false;
  std::int64_t int_ = 0;
  double num_ = 0.0;
  std::string str_;
  friend struct KeyHash;
};

struct KeyHash {
  std::size_t operator()(const Key& key) const;
};

/// 一个自持的纯数据值。默认构造 = nil。
///
/// `Table` 通过 unique_ptr 挂载以打破值/表的递归定义；拷贝构造深拷贝整棵树，
/// 所以编辑一份值时不会影响另一份（不共享可变节点）。
class Value {
 public:
  Value();
  Value(std::nullptr_t);
  Value(bool v);
  Value(std::int64_t v);
  Value(int v);
  Value(double v);
  Value(std::string_view v);
  Value(const char* v);
  Value(std::string v);
  Value(Table table);
  ~Value();

  Value(const Value& other);
  Value(Value&& other) noexcept;
  Value& operator=(const Value& other);
  Value& operator=(Value&& other) noexcept;

  static Value nil();
  static Value boolean(bool v);
  static Value integer(std::int64_t v);
  static Value number(double v);
  static Value string(std::string_view v);
  static Value table(Table table);
  static Value table();

  ValueKind get_type() const;
  ValueKind kind() const;
  bool is_nil() const;
  bool is_boolean() const;
  bool is_bool() const;
  bool is_integer() const;
  bool is_number() const;
  bool is_string() const;
  bool is_table() const;

  /// 类型化读取：类型严格匹配，不做静默转换（Integer 不是 Number，反之亦然）。
  /// 失败返回 DataError::Code::Type；`path` 给定时写进 `DataError::path` 与消息。
  std::expected<bool, DataError> as_bool(std::string_view path = {}) const;
  std::expected<std::int64_t, DataError> as_integer(
      std::string_view path = {}) const;
  std::expected<double, DataError> as_number(std::string_view path = {}) const;
  std::expected<std::string_view, DataError> as_string(
      std::string_view path = {}) const;
  std::expected<const Table*, DataError> as_table(
      std::string_view path = {}) const;
  std::expected<Table*, DataError> as_table(std::string_view path = {});

  friend bool operator==(const Value& a, const Value& b);

 private:
  ValueKind kind_ = ValueKind::Nil;
  bool bool_ = false;
  std::int64_t int_ = 0;
  double num_ = 0.0;
  std::string str_;
  std::unique_ptr<Table> table_;
};

/// 纯数据表：位置数组部分（`array_`，0-based、保序）与显式映射部分
/// （`map_`，键值对、保插入序）分开保存。
///
/// 不变量：映射里不会有整数键落在 `[0, array_.size())`（那会和位置元素撞同一个
/// 逻辑键）。写重复键采用**后写覆盖**：显式写整数键命中数组槽时覆盖该槽，否则写
/// 映射；`append` 撞到同索引的显式整数键时后者被覆盖（保持 Lua 的最后写入语义）。
/// 失败路径（`insert` 越界/撞键、`erase_*` 缺键）返回错误且表不变。
class Table {
 public:
  struct Entry {
    Key key;
    Value value;
  };

  Table() = default;

  // ---- 位置数组部分 ----
  std::size_t length() const;    ///< 数组长度（`#t` 的计数口径）
  std::size_t size() const;      ///< 同 length()（sol2 的 table::size 口径）
  std::size_t array_size() const;
  std::size_t map_size() const;
  std::size_t entry_count() const;  ///< 数组元素 + 显式映射条目
  const std::vector<Value>& array() const;
  Value* array_at(std::size_t index);
  const Value* array_at(std::size_t index) const;
  Table& append(Value value);
  /// sol2 `table::add` 同义名：追加到数组尾。
  Table& add(Value value);
  std::expected<void, DataError> insert(std::size_t index, Value value);
  std::expected<Value, DataError> erase_array(std::size_t index);

  // ---- 显式映射部分（插入序）----
  const std::vector<Entry>& entries() const;
  Value* find(std::string_view key);
  const Value* find(std::string_view key) const;
  Value* find(const char* key);
  const Value* find(const char* key) const;
  Value* find(const Key& key);
  const Value* find(const Key& key) const;
  Value* find(std::int64_t key);
  const Value* find(std::int64_t key) const;
  Value* find(int key);
  const Value* find(int key) const;
  Value* find(bool key);
  const Value* find(bool key) const;
  Value* find(double key);
  const Value* find(double key) const;
  bool contains(std::string_view key) const;
  bool contains(const char* key) const;
  bool contains(const Key& key) const;
  bool contains(std::int64_t key) const;
  bool contains(int key) const;
  bool contains(bool key) const;
  bool contains(double key) const;

  /// 读：缺键返回 nil（与 sol2 `table::get` 的方便入口同形）；需要可归因路径
  /// 错误时用 `find_path` / `get_*`。注意 `get` 返回的是拷贝，`Value::as_table()`
  /// 的裸指针只在那个 Value 活着期间有效；读已有子表请用 `find` 取稳定指针。
  Value get(std::string_view key) const;
  Value get(const char* key) const;
  Value get(const Key& key) const;
  Value get(std::int64_t key) const;
  Value get(int key) const;
  Value get(bool key) const;
  Value get(double key) const;

  /// 写：覆盖已有键或追加到映射尾；整数键命中数组槽时覆盖数组槽。
  /// 返回 *this 便于链式构造（与 sol2 `table::set` 一致）。
  Table& set(std::string_view key, Value value);
  Table& set(const char* key, Value value);
  Table& set(std::int64_t key, Value value);
  Table& set(int key, Value value);
  Table& set(bool key, Value value);
  Table& set(const Key& key, Value value);

  /// 删：缺键返回 Code::Missing 且表不变；整数键命中数组槽时删数组元素（后续
  /// 位置元素左移，与 `erase_array` 同义）。
  std::expected<Value, DataError> erase(std::string_view key);
  std::expected<Value, DataError> erase(const char* key);
  std::expected<Value, DataError> erase(std::int64_t key);
  std::expected<Value, DataError> erase(int key);
  std::expected<Value, DataError> erase(bool key);
  std::expected<Value, DataError> erase(double key);
  std::expected<Value, DataError> erase(const Key& key);

  /// 语义相等：数组逐元素相等；映射按 (key→value) 集合相等（不比较插入序——
  /// `sort_keys` 序列化后重解析仍应语义相等）。
  friend bool operator==(const Table& a, const Table& b);

 private:
  Value* find_in_map(const Key& key);
  const Value* find_in_map(const Key& key) const;
  void erase_map_at(std::size_t pos);
  void rebuild_index();

  std::vector<Value> array_;
  std::vector<Entry> map_;
  std::unordered_map<Key, std::size_t, KeyHash> map_index_;
};

/// 路径元素：字符串键或整数键（与 sol2 `t["a"][0]` 的链式访问同构，带错误返回）。
struct PathKey {
  enum class Kind : std::uint8_t { String, Integer };

  PathKey(std::string_view key);
  PathKey(const std::string& key);
  PathKey(const char* key);
  PathKey(std::int64_t index);
  PathKey(int index);

  Kind kind() const;
  std::string_view string_key() const;
  std::int64_t integer_key() const;

 private:
  Kind kind_;
  std::string string_;
  std::int64_t integer_ = 0;
};

// ---- 路径读写（失败不留下半修改状态；错误带路径）----
std::expected<const Value*, DataError> find_path(
    const Value& root, std::span<const PathKey> path);
std::expected<Value*, DataError> find_path(Value& root,
                                           std::span<const PathKey> path);
std::expected<const Value*, DataError> find_path(
    const Value& root, std::initializer_list<PathKey> path);
std::expected<Value*, DataError> find_path(Value& root,
                                           std::initializer_list<PathKey> path);

/// 写路径：空路径 = 替换整个 root；中间节点缺失/非表 = 报错且 root 不变；
/// 末段字符串键写入映射，末段整数键命中数组槽则覆盖数组，否则写映射整数键
/// （要追加数组请用 `Table::append` / `insert` / `erase_array`）。
std::expected<void, DataError> set_path(Value& root,
                                        std::span<const PathKey> path,
                                        Value value);
std::expected<void, DataError> set_path(Value& root,
                                        std::initializer_list<PathKey> path,
                                        Value value);

std::expected<Value, DataError> erase_path(Value& root,
                                           std::span<const PathKey> path);
std::expected<Value, DataError> erase_path(
    Value& root, std::initializer_list<PathKey> path);

// ---- 类型化路径读取（类型不符/缺键点名路径）----
std::expected<bool, DataError> get_bool(const Value& root,
                                        std::span<const PathKey> path);
std::expected<bool, DataError> get_bool(
    const Value& root, std::initializer_list<PathKey> path);
std::expected<std::int64_t, DataError> get_integer(
    const Value& root, std::span<const PathKey> path);
std::expected<std::int64_t, DataError> get_integer(
    const Value& root, std::initializer_list<PathKey> path);
std::expected<double, DataError> get_number(const Value& root,
                                            std::span<const PathKey> path);
std::expected<double, DataError> get_number(
    const Value& root, std::initializer_list<PathKey> path);
std::expected<std::string_view, DataError> get_string(
    const Value& root, std::span<const PathKey> path);
std::expected<std::string_view, DataError> get_string(
    const Value& root, std::initializer_list<PathKey> path);
std::expected<const Table*, DataError> get_table(
    const Value& root, std::span<const PathKey> path);
std::expected<const Table*, DataError> get_table(
    const Value& root, std::initializer_list<PathKey> path);
std::expected<Table*, DataError> get_table(Value& root,
                                           std::span<const PathKey> path);
std::expected<Table*, DataError> get_table(Value& root,
                                           std::initializer_list<PathKey> path);

/// 数据源码解析上限。0 = 该项不设上限（默认档四项都开着）。
struct ParseLimits {
  std::size_t max_source_bytes = 16u * 1024u * 1024u;
  std::size_t max_depth = 64;
  std::size_t max_entries = 1'000'000;
  std::size_t max_string_bytes = 16u * 1024u * 1024u;
};

/// 规范化写出选项。
struct EmitOptions {
  bool sort_keys = false;       ///< false = 映射保插入序；true = 按稳定全序排序
  bool trailing_newline = true; ///< 文件末尾换行
  bool include_return = true;   ///< 顶层加 `return `（配置档案默认形态）
  /// NaN/Inf 默认拒绝写出（不可往返）；显式开启时写成 `nan`/`inf`/`-inf`
  /// （仅供诊断，不保证能被数据解析器读回）。
  bool allow_non_finite = false;
  std::size_t max_depth = 256;  ///< 序列化递归深度上限（0 = 不限）
  /// 若非空，规范化写出时先输出 `lua.header::emit(*header)` 再写值，防止
  /// 编辑器写回数据档/sidecar 时抹掉 `--!role` 等文件头。
  std::optional<header::Header> header;
};

/// 数据源码解析选项：上限 + 可选文件头读取/校验。
struct ParseOptions {
  ParseLimits limits;
  /// 若非空，解析成功后把 `--!` 文件头写入 `*out_header`（即使为空头也写默认值）。
  header::Header* out_header = nullptr;
  /// 可选文件头策略：返回 `std::nullopt` 放行，返回非空字符串为拒绝原因
  /// （在解析值之前裁决，拒绝时值正文一行都不解析）。
  std::function<std::optional<std::string>(const header::Header&)> header_policy;
};

/// 解析纯数据字面量源码。顶层接受 `return <值>` 或裸 `<值>`；只接受一个值。
/// 失败 = 带 chunk:line:col（0-based）与原因的 DataError，绝不抛 C++ 异常（OOM 除外）。
std::expected<Value, DataError> parse_data_source(
    std::string_view source, std::string_view chunk_name = "<data>",
    const ParseLimits& limits = {});

/// 带文件头读取/校验的解析入口（`--!` 语法统一由 `lua.header::parse` 裁决）。
std::expected<Value, DataError> parse_data_source(
    std::string_view source, std::string_view chunk_name,
    const ParseOptions& options);

/// 规范化写出 Lua 数据字面量源码；确定性（同值同选项逐字节相同）。
std::expected<std::string, DataError> emit_data_source(
    const Value& value, const EmitOptions& options = {});

// ===========================================================================
// 内部实现细节（对外不应依赖；放在 detail 下避免污染 API 面）
// ===========================================================================
namespace detail {

DataError make_value_error(DataError::Code code, std::string_view path,
                           std::string message);
std::string path_to_string(std::span<const PathKey> path);
DataError make_parse_error(std::string_view chunk, std::int64_t line,
                           std::int64_t column, DataError::Code code,
                           std::string message);
const char* kind_name(ValueKind kind);
const char* expected_name(ValueKind kind);

std::string key_path_label(const Key& key);
std::string child_path_index(std::string_view base, std::size_t index);
std::string child_path_string(std::string_view base, std::string_view key);

std::expected<void, DataError> emit_value(const Value& value, std::size_t indent,
                                          std::string_view path,
                                          const EmitOptions& options,
                                          std::size_t depth, std::string& out);

}  // namespace detail

// ===========================================================================
// Key / Value / Table 方法实现
// ===========================================================================

Key::Key(bool v) : kind_(Kind::Boolean), bool_(v) {}
Key::Key(std::int64_t v) : kind_(Kind::Integer), int_(v) {}
Key::Key(int v) : Key(static_cast<std::int64_t>(v)) {}
Key::Key(std::string_view v) : kind_(Kind::String), str_(v) {}
Key::Key(const char* v) : kind_(Kind::String), str_(v) {}
Key::Key(std::string v) : kind_(Kind::String), str_(std::move(v)) {}

std::expected<Key, DataError> Key::number(double v) {
  if (std::isnan(v))
    return std::unexpected(detail::make_value_error(
        DataError::Code::Rejected, {},
        "NaN cannot be used as a table key"));
  Key key{std::int64_t{0}};
  key.kind_ = Kind::Number;
  key.num_ = v;
  return key;
}

Key::Kind Key::kind() const { return kind_; }
bool Key::is_boolean() const { return kind_ == Kind::Boolean; }
bool Key::is_integer() const { return kind_ == Kind::Integer; }
bool Key::is_number() const { return kind_ == Kind::Number; }
bool Key::is_string() const { return kind_ == Kind::String; }
bool Key::boolean_value() const { return bool_; }
std::int64_t Key::integer_value() const { return int_; }
double Key::number_value() const { return num_; }
std::string_view Key::string_value() const { return str_; }

bool Key::operator==(const Key& other) const {
  if (kind_ != other.kind_) return false;
  switch (kind_) {
    case Kind::Boolean:
      return bool_ == other.bool_;
    case Kind::Integer:
      return int_ == other.int_;
    case Kind::Number:
      return num_ == other.num_;
    case Kind::String:
      return str_ == other.str_;
  }
  return false;
}

std::size_t KeyHash::operator()(const Key& key) const {
  std::size_t h = 1469598103934665603ULL;
  auto mix = [&h](std::size_t v) {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  };
  mix(static_cast<std::size_t>(key.kind_));
  switch (key.kind_) {
    case Key::Kind::Boolean:
      mix(key.bool_ ? 1u : 0u);
      break;
    case Key::Kind::Integer:
      mix(std::hash<std::int64_t>{}(key.int_));
      break;
    case Key::Kind::Number: {
      // +0.0 与 -0.0 相等，哈希也必须一致。
      const double canonical = key.num_ == 0.0 ? 0.0 : key.num_;
      mix(std::hash<double>{}(canonical));
      break;
    }
    case Key::Kind::String:
      mix(std::hash<std::string_view>{}(key.str_));
      break;
  }
  return h;
}

Value::Value() : kind_(ValueKind::Nil) {}
Value::Value(std::nullptr_t) : kind_(ValueKind::Nil) {}
Value::Value(bool v) : kind_(ValueKind::Bool), bool_(v) {}
Value::Value(std::int64_t v) : kind_(ValueKind::Integer), int_(v) {}
Value::Value(int v) : Value(static_cast<std::int64_t>(v)) {}
Value::Value(double v) : kind_(ValueKind::Number), num_(v) {}
Value::Value(std::string_view v) : kind_(ValueKind::String), str_(v) {}
Value::Value(const char* v) : kind_(ValueKind::String), str_(v) {}
Value::Value(std::string v) : kind_(ValueKind::String), str_(std::move(v)) {}
Value::Value(Table table)
    : kind_(ValueKind::Table), table_(std::make_unique<Table>(std::move(table))) {}
Value::~Value() = default;

Value::Value(const Value& other)
    : kind_(other.kind_),
      bool_(other.bool_),
      int_(other.int_),
      num_(other.num_),
      str_(other.str_),
      table_(other.table_ ? std::make_unique<Table>(*other.table_) : nullptr) {}

Value::Value(Value&& other) noexcept = default;
Value& Value::operator=(const Value& other) {
  if (this == &other) return *this;
  Value copy(other);
  *this = std::move(copy);
  return *this;
}
Value& Value::operator=(Value&& other) noexcept = default;

Value Value::nil() { return Value(); }
Value Value::boolean(bool v) { return Value(v); }
Value Value::integer(std::int64_t v) { return Value(v); }
Value Value::number(double v) { return Value(v); }
Value Value::string(std::string_view v) { return Value(v); }
Value Value::table(Table table) { return Value(std::move(table)); }
Value Value::table() { return Value(Table{}); }

ValueKind Value::get_type() const { return kind_; }
ValueKind Value::kind() const { return kind_; }
bool Value::is_nil() const { return kind_ == ValueKind::Nil; }
bool Value::is_boolean() const { return kind_ == ValueKind::Bool; }
bool Value::is_bool() const { return kind_ == ValueKind::Bool; }
bool Value::is_integer() const { return kind_ == ValueKind::Integer; }
bool Value::is_number() const { return kind_ == ValueKind::Number; }
bool Value::is_string() const { return kind_ == ValueKind::String; }
bool Value::is_table() const { return kind_ == ValueKind::Table; }

std::expected<bool, DataError> Value::as_bool(std::string_view path) const {
  if (kind_ != ValueKind::Bool)
    return std::unexpected(detail::make_value_error(
        DataError::Code::Type, path,
        std::string("type mismatch: expected ") +
            detail::expected_name(ValueKind::Bool) + ", got " +
            detail::kind_name(kind_)));
  return bool_;
}

std::expected<std::int64_t, DataError> Value::as_integer(
    std::string_view path) const {
  if (kind_ != ValueKind::Integer)
    return std::unexpected(detail::make_value_error(
        DataError::Code::Type, path,
        std::string("type mismatch: expected ") +
            detail::expected_name(ValueKind::Integer) + ", got " +
            detail::kind_name(kind_)));
  return int_;
}

std::expected<double, DataError> Value::as_number(std::string_view path) const {
  if (kind_ != ValueKind::Number)
    return std::unexpected(detail::make_value_error(
        DataError::Code::Type, path,
        std::string("type mismatch: expected ") +
            detail::expected_name(ValueKind::Number) + ", got " +
            detail::kind_name(kind_)));
  return num_;
}

std::expected<std::string_view, DataError> Value::as_string(
    std::string_view path) const {
  if (kind_ != ValueKind::String)
    return std::unexpected(detail::make_value_error(
        DataError::Code::Type, path,
        std::string("type mismatch: expected ") +
            detail::expected_name(ValueKind::String) + ", got " +
            detail::kind_name(kind_)));
  return std::string_view(str_);
}

std::expected<const Table*, DataError> Value::as_table(
    std::string_view path) const {
  if (kind_ != ValueKind::Table)
    return std::unexpected(detail::make_value_error(
        DataError::Code::Type, path,
        std::string("type mismatch: expected ") +
            detail::expected_name(ValueKind::Table) + ", got " +
            detail::kind_name(kind_)));
  return table_.get();
}

std::expected<Table*, DataError> Value::as_table(std::string_view path) {
  if (kind_ != ValueKind::Table)
    return std::unexpected(detail::make_value_error(
        DataError::Code::Type, path,
        std::string("type mismatch: expected ") +
            detail::expected_name(ValueKind::Table) + ", got " +
            detail::kind_name(kind_)));
  return table_.get();
}

bool operator==(const Value& a, const Value& b) {
  if (a.kind_ != b.kind_) return false;
  switch (a.kind_) {
    case ValueKind::Nil:
      return true;
    case ValueKind::Bool:
      return a.bool_ == b.bool_;
    case ValueKind::Integer:
      return a.int_ == b.int_;
    case ValueKind::Number:
      return a.num_ == b.num_;
    case ValueKind::String:
      return a.str_ == b.str_;
    case ValueKind::Table:
      return *a.table_ == *b.table_;
  }
  return false;
}

std::size_t Table::length() const { return array_.size(); }
std::size_t Table::size() const { return array_.size(); }
std::size_t Table::array_size() const { return array_.size(); }
std::size_t Table::map_size() const { return map_.size(); }
std::size_t Table::entry_count() const { return array_.size() + map_.size(); }
const std::vector<Value>& Table::array() const { return array_; }

Value* Table::array_at(std::size_t index) {
  return index < array_.size() ? &array_[index] : nullptr;
}
const Value* Table::array_at(std::size_t index) const {
  return index < array_.size() ? &array_[index] : nullptr;
}

Table& Table::append(Value value) {
  const std::size_t next = array_.size();
  Key key{static_cast<std::int64_t>(next)};
  auto it = map_index_.find(key);
  if (it != map_index_.end()) erase_map_at(it->second);
  array_.push_back(std::move(value));
  return *this;
}

Table& Table::add(Value value) { return append(std::move(value)); }

std::expected<void, DataError> Table::insert(std::size_t index, Value value) {
  if (index > array_.size())
    return std::unexpected(detail::make_value_error(
        DataError::Code::Conflict, {},
        "insert index " + std::to_string(index) +
            " is out of range (array length " +
            std::to_string(array_.size()) + ")"));
  // 插入后数组长度 N+1，覆盖 [0,N]；原本映射里若恰有整数键 N 就会撞键。
  const Key boundary{static_cast<std::int64_t>(array_.size())};
  if (map_index_.find(boundary) != map_index_.end())
    return std::unexpected(detail::make_value_error(
        DataError::Code::Conflict, {},
        "insert would collide with explicit integer key " +
            std::to_string(array_.size())));
  array_.insert(array_.begin() + static_cast<std::ptrdiff_t>(index),
                std::move(value));
  return {};
}

std::expected<Value, DataError> Table::erase_array(std::size_t index) {
  if (index >= array_.size())
    return std::unexpected(detail::make_value_error(
        DataError::Code::Missing, {},
        "array index " + std::to_string(index) + " is out of range (array length " +
            std::to_string(array_.size()) + ")"));
  Value removed = std::move(array_[index]);
  array_.erase(array_.begin() + static_cast<std::ptrdiff_t>(index));
  return removed;
}

const std::vector<Table::Entry>& Table::entries() const { return map_; }

Value* Table::find_in_map(const Key& key) {
  auto it = map_index_.find(key);
  if (it == map_index_.end()) return nullptr;
  return &map_[it->second].value;
}
const Value* Table::find_in_map(const Key& key) const {
  auto it = map_index_.find(key);
  if (it == map_index_.end()) return nullptr;
  return &map_[it->second].value;
}

Value* Table::find(const Key& key) {
  if (key.is_integer()) {
    const std::int64_t k = key.integer_value();
    if (k >= 0 && static_cast<std::size_t>(k) < array_.size())
      return &array_[static_cast<std::size_t>(k)];
  }
  return find_in_map(key);
}
const Value* Table::find(const Key& key) const {
  if (key.is_integer()) {
    const std::int64_t k = key.integer_value();
    if (k >= 0 && static_cast<std::size_t>(k) < array_.size())
      return &array_[static_cast<std::size_t>(k)];
  }
  return find_in_map(key);
}
Value* Table::find(std::string_view key) { return find_in_map(Key{key}); }
const Value* Table::find(std::string_view key) const {
  return find_in_map(Key{key});
}
Value* Table::find(const char* key) { return find(std::string_view(key)); }
const Value* Table::find(const char* key) const {
  return find(std::string_view(key));
}
Value* Table::find(std::int64_t key) { return find(Key{key}); }
const Value* Table::find(std::int64_t key) const { return find(Key{key}); }
Value* Table::find(int key) { return find(Key{key}); }
const Value* Table::find(int key) const { return find(Key{key}); }
Value* Table::find(bool key) { return find(Key{key}); }
const Value* Table::find(bool key) const { return find(Key{key}); }
Value* Table::find(double key) {
  auto made = Key::number(key);
  return made ? find(*made) : nullptr;
}
const Value* Table::find(double key) const {
  auto made = Key::number(key);
  return made ? find(*made) : nullptr;
}

bool Table::contains(std::string_view key) const { return find(key) != nullptr; }
bool Table::contains(const char* key) const { return find(key) != nullptr; }
bool Table::contains(const Key& key) const { return find(key) != nullptr; }
bool Table::contains(std::int64_t key) const { return find(key) != nullptr; }
bool Table::contains(int key) const { return find(key) != nullptr; }
bool Table::contains(bool key) const { return find(key) != nullptr; }
bool Table::contains(double key) const { return find(key) != nullptr; }

Value Table::get(std::string_view key) const {
  const Value* v = find(key);
  return v ? *v : Value{};
}
Value Table::get(const char* key) const { return get(std::string_view(key)); }
Value Table::get(const Key& key) const {
  const Value* v = find(key);
  return v ? *v : Value{};
}
Value Table::get(std::int64_t key) const {
  const Value* v = find(key);
  return v ? *v : Value{};
}
Value Table::get(int key) const { return get(static_cast<std::int64_t>(key)); }
Value Table::get(bool key) const {
  const Value* v = find(key);
  return v ? *v : Value{};
}
Value Table::get(double key) const {
  const Value* v = find(key);
  return v ? *v : Value{};
}

Table& Table::set(const Key& key, Value value) {
  if (key.is_integer()) {
    const std::int64_t k = key.integer_value();
    if (k >= 0 && static_cast<std::size_t>(k) < array_.size()) {
      array_[static_cast<std::size_t>(k)] = std::move(value);
      return *this;
    }
  }
  auto it = map_index_.find(key);
  if (it != map_index_.end()) {
    map_[it->second].value = std::move(value);
    return *this;
  }
  const std::size_t pos = map_.size();
  map_.push_back(Entry{key, std::move(value)});
  try {
    map_index_.emplace(key, pos);
  } catch (...) {
    map_.pop_back();
    throw;
  }
  return *this;
}
Table& Table::set(std::string_view key, Value value) {
  return set(Key{key}, std::move(value));
}
Table& Table::set(const char* key, Value value) {
  return set(std::string_view(key), std::move(value));
}
Table& Table::set(std::int64_t key, Value value) {
  return set(Key{key}, std::move(value));
}
Table& Table::set(int key, Value value) {
  return set(Key{key}, std::move(value));
}
Table& Table::set(bool key, Value value) {
  return set(Key{key}, std::move(value));
}

void Table::erase_map_at(std::size_t pos) {
  map_.erase(map_.begin() + static_cast<std::ptrdiff_t>(pos));
  rebuild_index();
}

void Table::rebuild_index() {
  map_index_.clear();
  map_index_.reserve(map_.size());
  for (std::size_t i = 0; i < map_.size(); ++i)
    map_index_.emplace(map_[i].key, i);
}

std::expected<Value, DataError> Table::erase(const Key& key) {
  if (key.is_integer()) {
    const std::int64_t k = key.integer_value();
    if (k >= 0 && static_cast<std::size_t>(k) < array_.size())
      return erase_array(static_cast<std::size_t>(k));
  }
  auto it = map_index_.find(key);
  if (it == map_index_.end())
    return std::unexpected(detail::make_value_error(
        DataError::Code::Missing, {},
        "key not found (" + detail::key_path_label(key) + ")"));
  const std::size_t pos = it->second;
  Value removed = std::move(map_[pos].value);
  erase_map_at(pos);
  return removed;
}

std::expected<Value, DataError> Table::erase(std::string_view key) {
  return erase(Key{key});
}
std::expected<Value, DataError> Table::erase(const char* key) {
  return erase(std::string_view(key));
}
std::expected<Value, DataError> Table::erase(std::int64_t key) {
  return erase(Key{key});
}
std::expected<Value, DataError> Table::erase(int key) {
  return erase(Key{key});
}
std::expected<Value, DataError> Table::erase(bool key) {
  return erase(Key{key});
}
std::expected<Value, DataError> Table::erase(double key) {
  auto made = Key::number(key);
  if (!made) return std::unexpected(std::move(made.error()));
  return erase(*made);
}

bool operator==(const Table& a, const Table& b) {
  if (a.array_.size() != b.array_.size()) return false;
  if (a.map_.size() != b.map_.size()) return false;
  for (std::size_t i = 0; i < a.array_.size(); ++i)
    if (!(a.array_[i] == b.array_[i])) return false;
  for (const auto& entry : a.map_) {
    const Value* other = b.find_in_map(entry.key);
    if (other == nullptr) return false;
    if (!(entry.value == *other)) return false;
  }
  return true;
}

// ===========================================================================
// 路径 API
// ===========================================================================

PathKey::PathKey(std::string_view key)
    : kind_(Kind::String), string_(key) {}
PathKey::PathKey(const std::string& key)
    : kind_(Kind::String), string_(key) {}
PathKey::PathKey(const char* key) : kind_(Kind::String), string_(key) {}
PathKey::PathKey(std::int64_t index) : kind_(Kind::Integer), integer_(index) {}
PathKey::PathKey(int index) : PathKey(static_cast<std::int64_t>(index)) {}

PathKey::Kind PathKey::kind() const { return kind_; }
std::string_view PathKey::string_key() const { return string_; }
std::int64_t PathKey::integer_key() const { return integer_; }

namespace detail {

std::string path_to_string(std::span<const PathKey> path) {
  if (path.empty()) return "$";
  std::string out = "$";
  for (const PathKey& seg : path) {
    if (seg.kind() == PathKey::Kind::String) {
      out.push_back('.');
      out += seg.string_key();
    } else {
      out.push_back('[');
      out += std::to_string(seg.integer_key());
      out.push_back(']');
    }
  }
  return out;
}

DataError make_value_error(DataError::Code code, std::string_view path,
                           std::string message) {
  DataError error;
  error.code = code;
  error.path = std::string(path);
  if (path.empty())
    error.message = std::move(message);
  else
    error.message = "at '" + std::string(path) + "': " + message;
  return error;
}

DataError make_parse_error(std::string_view chunk, std::int64_t line,
                           std::int64_t column, DataError::Code code,
                           std::string message) {
  DataError error;
  error.code = code;
  error.line = line;
  error.column = column;
  error.message = std::string(chunk) + ":" + std::to_string(line) + ":" +
                  std::to_string(column) + ": " + message;
  return error;
}

const char* kind_name(ValueKind kind) {
  switch (kind) {
    case ValueKind::Nil: return "nil";
    case ValueKind::Bool: return "boolean";
    case ValueKind::Integer: return "integer";
    case ValueKind::Number: return "number";
    case ValueKind::String: return "string";
    case ValueKind::Table: return "table";
  }
  return "unknown";
}

const char* expected_name(ValueKind kind) { return kind_name(kind); }

const Value* lookup_path(const Value& root, std::span<const PathKey> path,
                         DataError& error) {
  const Value* current = &root;
  for (std::size_t i = 0; i < path.size(); ++i) {
    const PathKey& seg = path[i];
    const std::string here =
        path_to_string(path.subspan(0, i + 1));
    const Table* table = current->is_table()
                             ? current->as_table(here).value_or(nullptr)
                             : nullptr;
    if (current->is_nil()) {
      error = make_value_error(DataError::Code::Missing, here,
                               "cannot traverse through nil");
      return nullptr;
    }
    if (table == nullptr) {
      error = make_value_error(
          DataError::Code::Type, here,
          std::string("cannot index a value of type ") +
              kind_name(current->kind()));
      return nullptr;
    }
    const Value* next = nullptr;
    if (seg.kind() == PathKey::Kind::String) {
      next = table->find(seg.string_key());
    } else {
      next = table->find(seg.integer_key());
    }
    if (next == nullptr) {
      std::string what;
      if (seg.kind() == PathKey::Kind::String)
        what = "key not found: '" + std::string(seg.string_key()) + "'";
      else
        what = "key not found: " + std::to_string(seg.integer_key());
      error = make_value_error(DataError::Code::Missing, here, what);
      return nullptr;
    }
    current = next;
  }
  return current;
}

Value* lookup_path(Value& root, std::span<const PathKey> path,
                   DataError& error) {
  const Value* found = lookup_path(std::as_const(root), path, error);
  if (found == nullptr) return nullptr;
  // 同一棵树里 const_cast 回可写指针；查找过程只读，不跨对象。
  return const_cast<Value*>(found);
}

Value* lookup_parent(Value& root, std::span<const PathKey> path,
                     DataError& error) {
  if (path.empty()) {
    error = make_value_error(DataError::Code::Rejected, {},
                             "empty path has no parent");
    return nullptr;
  }
  return lookup_path(root, path.subspan(0, path.size() - 1), error);
}

}  // namespace detail

std::expected<const Value*, DataError> find_path(
    const Value& root, std::span<const PathKey> path) {
  DataError error;
  const Value* found = detail::lookup_path(root, path, error);
  if (found == nullptr) return std::unexpected(std::move(error));
  return found;
}

std::expected<Value*, DataError> find_path(Value& root,
                                           std::span<const PathKey> path) {
  DataError error;
  Value* found = detail::lookup_path(root, path, error);
  if (found == nullptr) return std::unexpected(std::move(error));
  return found;
}

std::expected<const Value*, DataError> find_path(
    const Value& root, std::initializer_list<PathKey> path) {
  return find_path(root, std::span<const PathKey>(path.begin(), path.size()));
}
std::expected<Value*, DataError> find_path(Value& root,
                                           std::initializer_list<PathKey> path) {
  return find_path(root, std::span<const PathKey>(path.begin(), path.size()));
}

std::expected<void, DataError> set_path(Value& root,
                                        std::span<const PathKey> path,
                                        Value value) {
  if (path.empty()) {
    root = std::move(value);
    return {};
  }
  DataError error;
  Value* parent = detail::lookup_parent(root, path, error);
  if (parent == nullptr) return std::unexpected(std::move(error));
  const std::string here = detail::path_to_string(path);
  if (!parent->is_table())
    return std::unexpected(detail::make_value_error(
        DataError::Code::Type, here,
        std::string("cannot index a value of type ") +
            detail::kind_name(parent->kind())));
  Table* table = parent->as_table(here).value_or(nullptr);
  const PathKey& last = path.back();
  if (last.kind() == PathKey::Kind::String)
    table->set(last.string_key(), std::move(value));
  else
    table->set(last.integer_key(), std::move(value));
  return {};
}

std::expected<void, DataError> set_path(Value& root,
                                        std::initializer_list<PathKey> path,
                                        Value value) {
  return set_path(root, std::span<const PathKey>(path.begin(), path.size()),
                  std::move(value));
}

std::expected<Value, DataError> erase_path(Value& root,
                                           std::span<const PathKey> path) {
  if (path.empty())
    return std::unexpected(detail::make_value_error(
        DataError::Code::Rejected, {}, "cannot erase the root value"));
  DataError error;
  Value* parent = detail::lookup_parent(root, path, error);
  if (parent == nullptr) return std::unexpected(std::move(error));
  const std::string here = detail::path_to_string(path);
  if (!parent->is_table())
    return std::unexpected(detail::make_value_error(
        DataError::Code::Type, here,
        std::string("cannot index a value of type ") +
            detail::kind_name(parent->kind())));
  Table* table = parent->as_table(here).value_or(nullptr);
  const PathKey& last = path.back();
  std::expected<Value, DataError> removed =
      last.kind() == PathKey::Kind::String
          ? table->erase(last.string_key())
          : table->erase(last.integer_key());
  if (!removed)
    return std::unexpected(detail::make_value_error(
        removed.error().code, here, removed.error().message));
  return removed;
}

std::expected<Value, DataError> erase_path(
    Value& root, std::initializer_list<PathKey> path) {
  return erase_path(root, std::span<const PathKey>(path.begin(), path.size()));
}

std::expected<bool, DataError> get_bool(const Value& root,
                                        std::span<const PathKey> path) {
  const std::string label = detail::path_to_string(path);
  auto found = find_path(root, path);
  if (!found) return std::unexpected(std::move(found.error()));
  return (*found)->as_bool(label);
}
std::expected<bool, DataError> get_bool(const Value& root,
                                        std::initializer_list<PathKey> path) {
  return get_bool(root, std::span<const PathKey>(path.begin(), path.size()));
}

std::expected<std::int64_t, DataError> get_integer(
    const Value& root, std::span<const PathKey> path) {
  const std::string label = detail::path_to_string(path);
  auto found = find_path(root, path);
  if (!found) return std::unexpected(std::move(found.error()));
  return (*found)->as_integer(label);
}
std::expected<std::int64_t, DataError> get_integer(
    const Value& root, std::initializer_list<PathKey> path) {
  return get_integer(root, std::span<const PathKey>(path.begin(), path.size()));
}

std::expected<double, DataError> get_number(const Value& root,
                                            std::span<const PathKey> path) {
  const std::string label = detail::path_to_string(path);
  auto found = find_path(root, path);
  if (!found) return std::unexpected(std::move(found.error()));
  return (*found)->as_number(label);
}
std::expected<double, DataError> get_number(
    const Value& root, std::initializer_list<PathKey> path) {
  return get_number(root, std::span<const PathKey>(path.begin(), path.size()));
}

std::expected<std::string_view, DataError> get_string(
    const Value& root, std::span<const PathKey> path) {
  const std::string label = detail::path_to_string(path);
  auto found = find_path(root, path);
  if (!found) return std::unexpected(std::move(found.error()));
  return (*found)->as_string(label);
}
std::expected<std::string_view, DataError> get_string(
    const Value& root, std::initializer_list<PathKey> path) {
  return get_string(root, std::span<const PathKey>(path.begin(), path.size()));
}

std::expected<const Table*, DataError> get_table(
    const Value& root, std::span<const PathKey> path) {
  const std::string label = detail::path_to_string(path);
  auto found = find_path(root, path);
  if (!found) return std::unexpected(std::move(found.error()));
  return (*found)->as_table(label);
}
std::expected<const Table*, DataError> get_table(
    const Value& root, std::initializer_list<PathKey> path) {
  return get_table(root, std::span<const PathKey>(path.begin(), path.size()));
}
std::expected<Table*, DataError> get_table(Value& root,
                                           std::span<const PathKey> path) {
  const std::string label = detail::path_to_string(path);
  auto found = find_path(root, path);
  if (!found) return std::unexpected(std::move(found.error()));
  return (*found)->as_table(label);
}
std::expected<Table*, DataError> get_table(Value& root,
                                           std::initializer_list<PathKey> path) {
  return get_table(root, std::span<const PathKey>(path.begin(), path.size()));
}

// ===========================================================================
// 数据源码解析器
// ===========================================================================

namespace detail {

enum class Tok : std::uint8_t {
  Eof,
  Name,
  Number,
  String,
  LBrace,
  RBrace,
  LBracket,
  RBracket,
  Eq,
  Comma,
  Semicolon,
  Minus,
  Dot,
  Other,
};

struct Token {
  Tok kind = Tok::Eof;
  std::size_t offset = 0;
  std::int64_t line = 0;
  std::int64_t column = 0;
  std::string text;  ///< Name 文本 / 字符串解码后的字节
  std::string raw;   ///< Number 的原始字面量（交给 lua.num 解析）
};

bool is_space_char(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' ||
         c == '\f';
}
bool is_digit_char(char c) { return c >= '0' && c <= '9'; }
bool is_ident_start(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
bool is_ident_continue(char c) {
  return is_ident_start(c) || is_digit_char(c);
}
int hex_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
void encode_utf8(std::string& out, std::uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
    return;
  }
  char buf[8];
  int n = 1;
  unsigned int mfb = 0x3f;
  do {
    buf[8 - (n++)] = static_cast<char>(0x80 | (cp & 0x3f));
    cp >>= 6;
    mfb >>= 1;
  } while (cp > mfb);
  buf[8 - n] = static_cast<char>((~mfb << 1) | cp);
  out.append(buf + 8 - n, static_cast<std::size_t>(n));
}

bool is_reserved_name(std::string_view name) {
  static constexpr std::string_view kReserved[] = {
      "and", "break", "do", "else", "elseif", "end", "false", "for",
      "function", "goto", "if", "in", "local", "nil", "not", "or",
      "repeat", "return", "then", "true", "until", "while"};
  for (std::string_view word : kReserved)
    if (name == word) return true;
  return false;
}

class DataLexer {
 public:
  DataLexer(std::string_view source, std::string_view chunk,
            const ParseLimits& limits)
      : src_(source), chunk_(chunk), limits_(limits) {}

  std::expected<Token, DataError> next() {
    if (auto skipped = skip_space_and_comments(); !skipped)
      return std::unexpected(std::move(skipped.error()));
    Token token;
    token.offset = pos_;
    token.line = line_;
    token.column = column_;
    if (eof()) {
      token.kind = Tok::Eof;
      return token;
    }
    const char c = peek();
    if (is_ident_start(c)) {
      while (!eof() && is_ident_continue(peek()))
        token.text.push_back(advance());
      token.kind = Tok::Name;
      return token;
    }
    if (is_digit_char(c) || (c == '.' && is_digit_char(peek_at(1))))
      return scan_number(std::move(token));
    if (c == '"' || c == '\'') {
      auto text = read_short_string(token.line, token.column);
      if (!text) return std::unexpected(std::move(text.error()));
      token.kind = Tok::String;
      token.text = std::move(*text);
      return token;
    }
    if (c == '[') {
      const int level = long_bracket_level();
      if (level >= 0) {
        auto text = read_long_string(level, token.line, token.column);
        if (!text) return std::unexpected(std::move(text.error()));
        token.kind = Tok::String;
        token.text = std::move(*text);
        return token;
      }
      advance();
      token.kind = Tok::LBracket;
      return token;
    }
    advance();
    switch (c) {
      case '{': token.kind = Tok::LBrace; break;
      case '}': token.kind = Tok::RBrace; break;
      case ']': token.kind = Tok::RBracket; break;
      case '=': token.kind = Tok::Eq; break;
      case ',': token.kind = Tok::Comma; break;
      case ';': token.kind = Tok::Semicolon; break;
      case '-': token.kind = Tok::Minus; break;
      case '.': token.kind = Tok::Dot; break;
      default:
        token.kind = Tok::Other;
        token.text.assign(1, c);
        break;
    }
    return token;
  }

  DataError error_at(std::int64_t line, std::int64_t column,
                     DataError::Code code, std::string message) const {
    return make_parse_error(chunk_, line, column, code, std::move(message));
  }

 private:
  bool eof() const { return pos_ >= src_.size(); }
  char peek() const { return eof() ? '\0' : src_[pos_]; }
  char peek_at(std::size_t offset) const {
    return pos_ + offset < src_.size() ? src_[pos_ + offset] : '\0';
  }
  char advance() {
    const char c = src_[pos_++];
    if (c == '\r' || c == '\n') {
      if (pos_ < src_.size()) {
        const char d = src_[pos_];
        if ((c == '\r' && d == '\n') || (c == '\n' && d == '\r')) ++pos_;
      }
      ++line_;
      column_ = 0;
    } else {
      ++column_;
    }
    return c;
  }

  bool over_string_limit(std::size_t size) const {
    return limits_.max_string_bytes != 0 &&
           size > limits_.max_string_bytes;
  }

  int long_bracket_level() const {
    if (pos_ >= src_.size() || src_[pos_] != '[') return -1;
    std::size_t i = pos_ + 1;
    int level = 0;
    while (i < src_.size() && src_[i] == '=') {
      ++level;
      ++i;
    }
    return (i < src_.size() && src_[i] == '[') ? level : -1;
  }

  void consume_long_open(int level) {
    // `[` + level 个 `=` + `[`
    for (int i = 0; i < level + 2; ++i) advance();
  }

  std::expected<void, DataError> skip_long_bracket(int level,
                                                   std::int64_t start_line,
                                                   std::int64_t start_col,
                                                   const char* what,
                                                   std::string* out) {
    consume_long_open(level);
    if (peek() == '\r' || peek() == '\n') advance();  // 首换行不进入正文
    for (;;) {
      if (eof())
        return std::unexpected(error_at(
            start_line, start_col, DataError::Code::Syntax,
            std::string("unfinished long ") + what));
      if (peek() == ']') {
        std::size_t i = pos_ + 1;
        int eq = 0;
        while (i < src_.size() && src_[i] == '=') {
          ++eq;
          ++i;
        }
        if (eq == level && i < src_.size() && src_[i] == ']') {
          for (int k = 0; k < level + 2; ++k) advance();
          return {};
        }
      }
      const char c = advance();
      if (out != nullptr) {
        if (c == '\r' || c == '\n')
          out->push_back('\n');
        else
          out->push_back(c);
        if (over_string_limit(out->size()))
          return std::unexpected(error_at(
              start_line, start_col, DataError::Code::Limit,
              "string length exceeds max_string_bytes=" +
                  std::to_string(limits_.max_string_bytes)));
      }
    }
  }

  std::expected<std::string, DataError> read_long_string(
      int level, std::int64_t start_line, std::int64_t start_col) {
    std::string out;
    auto skipped =
        skip_long_bracket(level, start_line, start_col, "string", &out);
    if (!skipped) return std::unexpected(std::move(skipped.error()));
    return out;
  }

  std::expected<std::string, DataError> read_short_string(
      std::int64_t start_line, std::int64_t start_col) {
    const char quote = advance();
    std::string out;
    auto push_byte = [&](char byte) -> std::expected<void, DataError> {
      out.push_back(byte);
      if (over_string_limit(out.size()))
        return std::unexpected(error_at(
            start_line, start_col, DataError::Code::Limit,
            "string length exceeds max_string_bytes=" +
                std::to_string(limits_.max_string_bytes)));
      return {};
    };
    while (!eof()) {
      const char c = peek();
      if (c == quote) {
        advance();
        return out;
      }
      if (c == '\r' || c == '\n')
        return std::unexpected(error_at(
            start_line, start_col, DataError::Code::Syntax,
            "unfinished string (newline in short string)"));
      if (c != '\\') {
        advance();
        if (auto pushed = push_byte(c); !pushed)
          return std::unexpected(std::move(pushed.error()));
        continue;
      }
      advance();  // backslash
      if (eof())
        return std::unexpected(error_at(
            start_line, start_col, DataError::Code::Syntax,
            "unfinished string"));
      const char esc = peek();
      if (esc == '\r' || esc == '\n') {
        advance();
        if (auto pushed = push_byte('\n'); !pushed)
          return std::unexpected(std::move(pushed.error()));
        continue;
      }
      advance();  // consume escape character
      switch (esc) {
        case 'a': if (auto r = push_byte('\a'); !r) return std::unexpected(std::move(r.error())); break;
        case 'b': if (auto r = push_byte('\b'); !r) return std::unexpected(std::move(r.error())); break;
        case 'f': if (auto r = push_byte('\f'); !r) return std::unexpected(std::move(r.error())); break;
        case 'n': if (auto r = push_byte('\n'); !r) return std::unexpected(std::move(r.error())); break;
        case 'r': if (auto r = push_byte('\r'); !r) return std::unexpected(std::move(r.error())); break;
        case 't': if (auto r = push_byte('\t'); !r) return std::unexpected(std::move(r.error())); break;
        case 'v': if (auto r = push_byte('\v'); !r) return std::unexpected(std::move(r.error())); break;
        case '\\': if (auto r = push_byte('\\'); !r) return std::unexpected(std::move(r.error())); break;
        case '"': if (auto r = push_byte('"'); !r) return std::unexpected(std::move(r.error())); break;
        case '\'': if (auto r = push_byte('\''); !r) return std::unexpected(std::move(r.error())); break;
        case 'z':
          while (!eof() && is_space_char(peek())) advance();
          break;
        case 'x': {
          const int h1 = hex_value(peek());
          if (h1 < 0)
            return std::unexpected(error_at(
                line_, column_, DataError::Code::Syntax,
                "invalid \\x escape (two hexadecimal digits expected)"));
          advance();
          const int h2 = hex_value(peek());
          if (h2 < 0)
            return std::unexpected(error_at(
                line_, column_, DataError::Code::Syntax,
                "invalid \\x escape (two hexadecimal digits expected)"));
          advance();
          if (auto r = push_byte(static_cast<char>((h1 << 4) | h2)); !r)
            return std::unexpected(std::move(r.error()));
          break;
        }
        case 'u': {
          if (peek() != '{')
            return std::unexpected(error_at(
                line_, column_, DataError::Code::Syntax,
                "missing '{' in \\u escape"));
          advance();
          std::uint64_t value = 0;
          int digits = 0;
          for (;;) {
            if (eof())
              return std::unexpected(error_at(
                  line_, column_, DataError::Code::Syntax,
                  "unfinished \\u escape"));
            if (peek() == '}') {
              advance();
              break;
            }
            const int h = hex_value(peek());
            if (h < 0)
              return std::unexpected(error_at(
                  line_, column_, DataError::Code::Syntax,
                  "invalid hexadecimal digit in \\u escape"));
            value = (value << 4) | static_cast<std::uint64_t>(h);
            if (value > 0x7fffffffULL)
              return std::unexpected(error_at(
                  line_, column_, DataError::Code::Syntax,
                  "UTF-8 value too large in \\u escape"));
            ++digits;
            advance();
          }
          if (digits == 0)
            return std::unexpected(error_at(
                line_, column_, DataError::Code::Syntax,
                "empty \\u escape"));
          std::string encoded;
          encode_utf8(encoded, static_cast<std::uint32_t>(value));
          if (over_string_limit(out.size() + encoded.size()))
            return std::unexpected(error_at(
                start_line, start_col, DataError::Code::Limit,
                "string length exceeds max_string_bytes=" +
                    std::to_string(limits_.max_string_bytes)));
          out += encoded;
          break;
        }
        default:
          if (is_digit_char(esc)) {
            int value = esc - '0';
            int digits = 1;
            while (digits < 3 && is_digit_char(peek())) {
              value = value * 10 + (peek() - '0');
              advance();
              ++digits;
            }
            if (value > 255)
              return std::unexpected(error_at(
                  line_, column_, DataError::Code::Syntax,
                  "decimal escape too large"));
            if (auto r = push_byte(static_cast<char>(value)); !r)
              return std::unexpected(std::move(r.error()));
          } else {
            return std::unexpected(error_at(
                line_, column_, DataError::Code::Syntax,
                std::string("invalid escape sequence '\\") + esc + "'"));
          }
          break;
      }
    }
    return std::unexpected(error_at(
        start_line, start_col, DataError::Code::Syntax,
        "unfinished string"));
  }

  std::expected<Token, DataError> scan_number(Token token) {
    std::string raw;
    const bool hex = peek() == '0' && (peek_at(1) == 'x' || peek_at(1) == 'X');
    auto malformed = [&]() -> std::expected<Token, DataError> {
      return std::unexpected(error_at(
          token.line, token.column, DataError::Code::Syntax,
          "malformed number near '" + raw + "'"));
    };
    if (hex) {
      raw.push_back(advance());
      raw.push_back(advance());
      bool any = false;
      while (!eof() && hex_value(peek()) >= 0) {
        raw.push_back(advance());
        any = true;
      }
      if (peek() == '.') {
        raw.push_back(advance());
        while (!eof() && hex_value(peek()) >= 0) {
          raw.push_back(advance());
          any = true;
        }
      }
      if (!any) return malformed();
      if (peek() == 'p' || peek() == 'P') {
        raw.push_back(advance());
        if (peek() == '+' || peek() == '-') raw.push_back(advance());
        int digits = 0;
        while (!eof() && is_digit_char(peek())) {
          raw.push_back(advance());
          ++digits;
        }
        if (digits == 0) return malformed();
      }
    } else {
      bool any = false;
      while (!eof() && is_digit_char(peek())) {
        raw.push_back(advance());
        any = true;
      }
      if (peek() == '.' && peek_at(1) != '.') {
        raw.push_back(advance());
        while (!eof() && is_digit_char(peek())) {
          raw.push_back(advance());
          any = true;
        }
      }
      if (!any) return malformed();
      if (peek() == 'e' || peek() == 'E') {
        raw.push_back(advance());
        if (peek() == '+' || peek() == '-') raw.push_back(advance());
        int digits = 0;
        while (!eof() && is_digit_char(peek())) {
          raw.push_back(advance());
          ++digits;
        }
        if (digits == 0) return malformed();
      }
    }
    token.kind = Tok::Number;
    token.raw = std::move(raw);
    return token;
  }

  std::expected<void, DataError> skip_space_and_comments() {
    for (;;) {
      while (!eof() && is_space_char(peek())) advance();
      if (pos_ + 1 < src_.size() && src_[pos_] == '-' &&
          src_[pos_ + 1] == '-') {
        const std::int64_t start_line = line_;
        const std::int64_t start_col = column_;
        advance();
        advance();
        if (!eof()) {
          const int level = long_bracket_level();
          if (level >= 0) {
            auto skipped = skip_long_bracket(level, start_line, start_col,
                                             "comment", nullptr);
            if (!skipped) return skipped;
          } else {
            while (!eof() && peek() != '\n' && peek() != '\r') advance();
          }
        }
        continue;
      }
      return {};
    }
  }

  std::string_view src_;
  std::string_view chunk_;
  ParseLimits limits_;
  std::size_t pos_ = 0;
  std::int64_t line_ = 0;
  std::int64_t column_ = 0;
};

class DataParser {
 public:
  DataParser(std::string_view source, std::string_view chunk,
             const ParseLimits& limits)
      : lexer_(source, chunk, limits), limits_(limits) {}

  std::expected<Value, DataError> parse() {
    auto first = lexer_.next();
    if (!first) return std::unexpected(std::move(first.error()));
    current_ = std::move(*first);
    if (current_.kind == Tok::Name && current_.text == "return") {
      const Token ret = current_;
      if (auto advanced = advance(); !advanced)
        return std::unexpected(std::move(advanced.error()));
      if (current_.kind == Tok::Eof || current_.kind == Tok::Semicolon)
        return std::unexpected(fail(
            current_, DataError::Code::Syntax,
            "expected a data value after 'return'"));
      auto value = parse_value();
      if (!value) return std::unexpected(std::move(value.error()));
      if (current_.kind == Tok::Semicolon) {
        if (auto advanced = advance(); !advanced)
          return std::unexpected(std::move(advanced.error()));
      }
      if (current_.kind != Tok::Eof)
        return std::unexpected(fail(
            current_, DataError::Code::Syntax,
            "unexpected token after top-level data value (only one value is allowed)"));
      return value;
    }
    if (current_.kind == Tok::Eof)
      return std::unexpected(fail(
          current_, DataError::Code::Syntax,
          "expected a data value, got end of input"));
    auto value = parse_value();
    if (!value) return std::unexpected(std::move(value.error()));
    if (current_.kind != Tok::Eof)
      return std::unexpected(fail(
          current_, DataError::Code::Syntax,
          "unexpected token after top-level data value (only one value is allowed)"));
    return value;
  }

 private:
  DataError fail(const Token& token, DataError::Code code,
                 std::string message) const {
    return lexer_.error_at(token.line, token.column, code,
                           std::move(message));
  }

  std::expected<void, DataError> advance() {
    if (has_peek_) {
      current_ = std::move(peek_);
      has_peek_ = false;
      return {};
    }
    auto next = lexer_.next();
    if (!next) return std::unexpected(std::move(next.error()));
    current_ = std::move(*next);
    return {};
  }

  std::expected<const Token*, DataError> peek_token() {
    if (!has_peek_) {
      auto next = lexer_.next();
      if (!next) return std::unexpected(std::move(next.error()));
      peek_ = std::move(*next);
      has_peek_ = true;
    }
    return &peek_;
  }

  std::expected<Value, DataError> parse_value() { return parse_value_at(0); }

  std::expected<Value, DataError> parse_value_at(std::size_t depth) {
    switch (current_.kind) {
      case Tok::Number:
        return parse_number(false);
      case Tok::String: {
        Value value = Value::string(current_.text);
        if (auto advanced = advance(); !advanced)
          return std::unexpected(std::move(advanced.error()));
        return value;
      }
      case Tok::Minus: {
        const Token minus = current_;
        if (auto advanced = advance(); !advanced)
          return std::unexpected(std::move(advanced.error()));
        if (current_.kind != Tok::Number)
          return std::unexpected(fail(
              minus, DataError::Code::Rejected,
              "unary '-' is only allowed on a numeric literal in a data source"));
        return parse_number(true, minus);
      }
      case Tok::LBrace:
        return parse_table(depth);
      case Tok::Name:
        return parse_name_value();
      case Tok::Eof:
        return std::unexpected(fail(
            current_, DataError::Code::Syntax,
            "expected a data value, got end of input"));
      default: {
        std::string what = current_.text.empty()
                               ? std::string(token_kind_label(current_.kind))
                               : ("'" + current_.text + "'");
        return std::unexpected(fail(
            current_, DataError::Code::Rejected,
            "unexpected token " + what +
                " (expressions/statements are not allowed in a data source)"));
      }
    }
  }

  static const char* token_kind_label(Tok kind) {
    switch (kind) {
      case Tok::Eof: return "end of input";
      case Tok::Name: return "name";
      case Tok::Number: return "number";
      case Tok::String: return "string";
      case Tok::LBrace: return "'{'";
      case Tok::RBrace: return "'}'";
      case Tok::LBracket: return "'['";
      case Tok::RBracket: return "']'";
      case Tok::Eq: return "'='";
      case Tok::Comma: return "','";
      case Tok::Semicolon: return "';'";
      case Tok::Minus: return "'-'";
      case Tok::Dot: return "'.'";
      case Tok::Other: return "other token";
    }
    return "token";
  }

  std::expected<Value, DataError> parse_number(bool negative,
                                               std::optional<Token> sign = {}) {
    const Token token = current_;
    const std::string text = (negative ? "-" : "") + current_.raw;
    const lua::num::Num_result parsed = lua::num::str2num(text.c_str());
    if (parsed.kind == lua::num::Num_result::none)
      return std::unexpected(fail(
          sign ? *sign : token, DataError::Code::Syntax,
          "malformed number near '" + token.raw + "'"));
    if (parsed.kind == lua::num::Num_result::flt && !std::isfinite(parsed.n))
      return std::unexpected(fail(
          sign ? *sign : token, DataError::Code::Rejected,
          "numeric literal is not finite (NaN/Inf are not data literals)"));
    Value value = parsed.kind == lua::num::Num_result::integer
                      ? Value::integer(parsed.i)
                      : Value::number(parsed.n);
    if (auto advanced = advance(); !advanced)
      return std::unexpected(std::move(advanced.error()));
    return value;
  }

  std::expected<Value, DataError> parse_name_value() {
    const std::string& name = current_.text;
    if (name == "nil") {
      if (auto advanced = advance(); !advanced)
        return std::unexpected(std::move(advanced.error()));
      return Value::nil();
    }
    if (name == "true" || name == "false") {
      const bool flag = name == "true";
      if (auto advanced = advance(); !advanced)
        return std::unexpected(std::move(advanced.error()));
      return Value::boolean(flag);
    }
    if (name == "function")
      return std::unexpected(fail(
          current_, DataError::Code::Rejected,
          "function definitions/literals are not allowed in a data source"));
    if (name == "if" || name == "for" || name == "while" || name == "do" ||
        name == "repeat" || name == "until" || name == "local" ||
        name == "end" || name == "then" || name == "else" ||
        name == "elseif" || name == "break" || name == "goto" ||
        name == "in" || name == "return")
      return std::unexpected(fail(
          current_, DataError::Code::Rejected,
          "statements are not allowed in a data source (expected a data literal)"));
    if (name == "and" || name == "or" || name == "not")
      return std::unexpected(fail(
          current_, DataError::Code::Rejected,
          "operator expressions are not allowed in a data source"));
    return std::unexpected(fail(
        current_, DataError::Code::Rejected,
        "identifier '" + name +
            "' is not a data literal (variables/field references/expressions are not allowed)"));
  }

  std::expected<void, DataError> expect(Tok kind, const char* message) {
    if (current_.kind != kind)
      return std::unexpected(fail(current_, DataError::Code::Syntax, message));
    return advance();
  }

  std::expected<Value, DataError> parse_table(std::size_t depth) {
    const Token open = current_;
    ++depth;
    if (limits_.max_depth != 0 && depth > limits_.max_depth)
      return std::unexpected(fail(
          open, DataError::Code::Limit,
          "table nesting depth exceeds max_depth=" +
              std::to_string(limits_.max_depth)));
    if (auto advanced = advance(); !advanced)
      return std::unexpected(std::move(advanced.error()));
    Table table;
    if (current_.kind == Tok::RBrace) {
      if (auto advanced = advance(); !advanced)
        return std::unexpected(std::move(advanced.error()));
      return Value::table(std::move(table));
    }
    for (;;) {
      if (current_.kind == Tok::Eof)
        return std::unexpected(fail(
            open, DataError::Code::Syntax,
            "unexpected end of input in table constructor (missing '}')"));
      const Token field_start = current_;
      if (current_.kind == Tok::LBracket) {
        if (auto advanced = advance(); !advanced)
          return std::unexpected(std::move(advanced.error()));
        const Token key_token = current_;
        auto key_value = parse_value_at(depth);
        if (!key_value)
          return std::unexpected(std::move(key_value.error()));
        Key key{std::int64_t{0}};
        if (key_value->is_string()) {
          key = Key{key_value->as_string().value_or(std::string_view{})};
        } else if (key_value->is_integer()) {
          key = Key{key_value->as_integer().value_or(0)};
        } else if (key_value->is_number()) {
          auto made = Key::number(key_value->as_number().value_or(0.0));
          if (!made)
            return std::unexpected(fail(
                key_token, DataError::Code::Rejected,
                "table key cannot be NaN"));
          key = std::move(*made);
        } else if (key_value->is_bool()) {
          key = Key{key_value->as_bool().value_or(false)};
        } else if (key_value->is_nil()) {
          return std::unexpected(fail(
              key_token, DataError::Code::Rejected,
              "table key cannot be nil"));
        } else {
          return std::unexpected(fail(
              key_token, DataError::Code::Rejected,
              "table key must be a scalar literal"));
        }
        if (auto expected = expect(Tok::RBracket, "expected ']' after table key");
            !expected)
          return std::unexpected(std::move(expected.error()));
        if (auto expected = expect(Tok::Eq, "expected '=' after table key");
            !expected)
          return std::unexpected(std::move(expected.error()));
        auto value = parse_value_at(depth);
        if (!value) return std::unexpected(std::move(value.error()));
        if (limits_.max_entries != 0 && entries_ >= limits_.max_entries)
          return std::unexpected(fail(
              field_start, DataError::Code::Limit,
              "table entry count exceeds max_entries=" +
                  std::to_string(limits_.max_entries)));
        ++entries_;
        table.set(key, std::move(*value));
      } else if (current_.kind == Tok::Name &&
                 !is_reserved_name(current_.text)) {
        auto peeked = peek_token();
        if (!peeked) return std::unexpected(std::move(peeked.error()));
        if ((*peeked)->kind != Tok::Eq)
          return std::unexpected(fail(
              current_, DataError::Code::Rejected,
              "identifier '" + current_.text +
                  "' is not a data value (variables/expressions are not allowed)"));
        const Key key{current_.text};
        if (auto advanced = advance(); !advanced)
          return std::unexpected(std::move(advanced.error()));
        if (auto expected = expect(Tok::Eq, "expected '=' after table key");
            !expected)
          return std::unexpected(std::move(expected.error()));
        auto value = parse_value_at(depth);
        if (!value) return std::unexpected(std::move(value.error()));
        if (limits_.max_entries != 0 && entries_ >= limits_.max_entries)
          return std::unexpected(fail(
              field_start, DataError::Code::Limit,
              "table entry count exceeds max_entries=" +
                  std::to_string(limits_.max_entries)));
        ++entries_;
        table.set(key, std::move(*value));
      } else {
        auto value = parse_value_at(depth);
        if (!value) return std::unexpected(std::move(value.error()));
        if (limits_.max_entries != 0 && entries_ >= limits_.max_entries)
          return std::unexpected(fail(
              field_start, DataError::Code::Limit,
              "table entry count exceeds max_entries=" +
                  std::to_string(limits_.max_entries)));
        ++entries_;
        table.append(std::move(*value));
      }
      if (current_.kind == Tok::Comma || current_.kind == Tok::Semicolon) {
        if (auto advanced = advance(); !advanced)
          return std::unexpected(std::move(advanced.error()));
        if (current_.kind == Tok::RBrace) {
          if (auto advanced2 = advance(); !advanced2)
            return std::unexpected(std::move(advanced2.error()));
          return Value::table(std::move(table));
        }
        continue;
      }
      if (current_.kind == Tok::RBrace) {
        if (auto advanced = advance(); !advanced)
          return std::unexpected(std::move(advanced.error()));
        return Value::table(std::move(table));
      }
      if (current_.kind == Tok::Eof)
        return std::unexpected(fail(
            open, DataError::Code::Syntax,
            "unexpected end of input in table constructor (missing '}')"));
      return std::unexpected(fail(
          current_, DataError::Code::Syntax,
          "expected ',' or ';' or '}' in table constructor"));
    }
  }

  DataLexer lexer_;
  ParseLimits limits_;
  Token current_;
  Token peek_;
  bool has_peek_ = false;
  std::size_t entries_ = 0;
};

}  // namespace detail

std::expected<Value, DataError> parse_data_source(std::string_view source,
                                                   std::string_view chunk_name,
                                                   const ParseLimits& limits) {
  ParseOptions options;
  options.limits = limits;
  return parse_data_source(source, chunk_name, options);
}

std::expected<Value, DataError> parse_data_source(std::string_view source,
                                                   std::string_view chunk_name,
                                                   const ParseOptions& options) {
  const ParseLimits& limits = options.limits;
  if (limits.max_source_bytes != 0 &&
      source.size() > limits.max_source_bytes)
    return std::unexpected(detail::make_parse_error(
        chunk_name, 0, 0, DataError::Code::Limit,
        "source length " + std::to_string(source.size()) +
            " bytes exceeds max_source_bytes=" +
            std::to_string(limits.max_source_bytes)));
  auto hdr = header::parse(source);
  if (!hdr) {
    return std::unexpected(detail::make_parse_error(
        chunk_name, hdr.error().line, 0, DataError::Code::Syntax,
        hdr.error().message));
  }
  if (options.out_header != nullptr) *options.out_header = *hdr;
  if (options.header_policy) {
    if (auto why = options.header_policy(*hdr)) {
      return std::unexpected(detail::make_parse_error(
          chunk_name, 0, 0, DataError::Code::Rejected, *why));
    }
  }
  detail::DataParser parser(source, chunk_name, limits);
  return parser.parse();
}

// ===========================================================================
// 规范化序列化
// ===========================================================================

namespace detail {

std::string key_path_label(const Key& key) {
  switch (key.kind()) {
    case Key::Kind::Boolean:
      return key.boolean_value() ? "true" : "false";
    case Key::Kind::Integer:
      return std::to_string(key.integer_value());
    case Key::Kind::Number: {
      char buf[64];
      const auto r = std::to_chars(buf, buf + sizeof buf, key.number_value());
      if (r.ec == std::errc{}) return std::string(buf, r.ptr);
      return "<number>";
    }
    case Key::Kind::String:
      return std::string(key.string_value());
  }
  return "<key>";
}

std::string child_path_index(std::string_view base, std::size_t index) {
  return std::string(base) + "[" + std::to_string(index) + "]";
}
std::string child_path_string(std::string_view base, std::string_view key) {
  return std::string(base) + "." + std::string(key);
}

void append_indent(std::string& out, std::size_t indent) {
  out.append(indent * 4, ' ');
}

void append_escaped_string(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const unsigned char c : text) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20 || c == 0x7f) {
          out.push_back('\\');
          out.push_back(static_cast<char>('0' + c / 100));
          out.push_back(static_cast<char>('0' + (c / 10) % 10));
          out.push_back(static_cast<char>('0' + c % 10));
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
}

std::expected<void, DataError> append_number(std::string& out, double value,
                                             const EmitOptions& options,
                                             std::string_view path) {
  if (!std::isfinite(value)) {
    if (!options.allow_non_finite)
      return std::unexpected(make_value_error(
          DataError::Code::Emit, path,
          "non-finite number cannot be serialized as a data literal "
          "(NaN/Inf rejected)"));
    if (std::isnan(value))
      out += "nan";
    else if (value < 0)
      out += "-inf";
    else
      out += "inf";
    return {};
  }
  char buf[64];
  const auto result = std::to_chars(buf, buf + sizeof buf, value);
  if (result.ec != std::errc{})
    return std::unexpected(make_value_error(
        DataError::Code::Emit, path, "failed to format floating-point number"));
  std::string text(buf, result.ptr);
  if (text.find_first_of(".eE") == std::string::npos)
    text += ".0";
  out += text;
  return {};
}

void append_integer(std::string& out, std::int64_t value) {
  char buf[32];
  const auto result = std::to_chars(buf, buf + sizeof buf, value);
  if (result.ec == std::errc{})
    out.append(buf, result.ptr);
  else
    out += std::to_string(value);
}

std::expected<void, DataError> append_key_literal(std::string& out,
                                                  const Key& key,
                                                  const EmitOptions& options,
                                                  std::string_view path) {
  switch (key.kind()) {
    case Key::Kind::Boolean:
      out += key.boolean_value() ? "true" : "false";
      return {};
    case Key::Kind::Integer:
      append_integer(out, key.integer_value());
      return {};
    case Key::Kind::Number:
      return append_number(out, key.number_value(), options, path);
    case Key::Kind::String:
      append_escaped_string(out, key.string_value());
      return {};
  }
  return {};
}

bool is_identifier_string(std::string_view text) {
  if (text.empty()) return false;
  if (!is_ident_start(text[0])) return false;
  for (const char c : text)
    if (!is_ident_continue(c)) return false;
  return !is_reserved_name(text);
}

int key_rank(const Key& key) {
  switch (key.kind()) {
    case Key::Kind::Boolean: return 0;
    case Key::Kind::Integer: return 1;
    case Key::Kind::Number: return 2;
    case Key::Kind::String: return 3;
  }
  return 4;
}

bool key_less(const Key& a, const Key& b) {
  const int ra = key_rank(a);
  const int rb = key_rank(b);
  if (ra != rb) return ra < rb;
  switch (a.kind()) {
    case Key::Kind::Boolean:
      return static_cast<int>(a.boolean_value()) <
             static_cast<int>(b.boolean_value());
    case Key::Kind::Integer:
      return a.integer_value() < b.integer_value();
    case Key::Kind::Number:
      return a.number_value() < b.number_value();
    case Key::Kind::String:
      return a.string_value() < b.string_value();
  }
  return false;
}

std::expected<void, DataError> emit_table(const Table& table,
                                          std::size_t indent,
                                          std::string_view path,
                                          const EmitOptions& options,
                                          std::size_t depth, std::string& out) {
  if (table.array().empty() && table.entries().empty()) {
    out += "{}";
    return {};
  }
  out += "{\n";
  for (std::size_t i = 0; i < table.array().size(); ++i) {
    append_indent(out, indent + 1);
    const std::string child = child_path_index(path, i);
    auto emitted = emit_value(table.array()[i], indent + 1, child, options,
                              depth + 1, out);
    if (!emitted) return emitted;
    out += ",\n";
  }
  std::vector<const Table::Entry*> map_entries;
  map_entries.reserve(table.entries().size());
  for (const auto& entry : table.entries())
    map_entries.push_back(&entry);
  if (options.sort_keys) {
    std::stable_sort(map_entries.begin(), map_entries.end(),
                     [](const Table::Entry* a, const Table::Entry* b) {
                       return key_less(a->key, b->key);
                     });
  }
  for (const Table::Entry* entry : map_entries) {
    append_indent(out, indent + 1);
    const std::string label = key_path_label(entry->key);
    const std::string child = entry->key.is_string()
                                  ? child_path_string(path, label)
                                  : (std::string(path) + "[" + label + "]");
    if (entry->key.is_string() &&
        is_identifier_string(entry->key.string_value())) {
      out += entry->key.string_value();
      out += " = ";
    } else {
      out.push_back('[');
      auto key_written = append_key_literal(out, entry->key, options, child);
      if (!key_written) return key_written;
      out += "] = ";
    }
    auto emitted = emit_value(entry->value, indent + 1, child, options,
                              depth + 1, out);
    if (!emitted) return emitted;
    out += ",\n";
  }
  append_indent(out, indent);
  out.push_back('}');
  return {};
}

std::expected<void, DataError> emit_value(const Value& value, std::size_t indent,
                                          std::string_view path,
                                          const EmitOptions& options,
                                          std::size_t depth, std::string& out) {
  switch (value.kind()) {
    case ValueKind::Nil:
      out += "nil";
      return {};
    case ValueKind::Bool:
      out += value.as_bool().value_or(false) ? "true" : "false";
      return {};
    case ValueKind::Integer:
      append_integer(out, value.as_integer().value_or(0));
      return {};
    case ValueKind::Number:
      return append_number(out, value.as_number().value_or(0.0), options, path);
    case ValueKind::String:
      append_escaped_string(out, value.as_string().value_or(std::string_view{}));
      return {};
    case ValueKind::Table: {
      if (options.max_depth != 0 && depth > options.max_depth)
        return std::unexpected(make_value_error(
            DataError::Code::Limit, path,
            "serialization nesting depth exceeds max_depth=" +
                std::to_string(options.max_depth)));
      const Table* table = value.as_table(path).value_or(nullptr);
      if (table == nullptr) return {};
      return emit_table(*table, indent, path, options, depth, out);
    }
  }
  return {};
}

}  // namespace detail

std::expected<std::string, DataError> emit_data_source(
    const Value& value, const EmitOptions& options) {
  std::string out;
  if (options.header) out += header::emit(*options.header);
  if (options.include_return) out += "return ";
  auto emitted = detail::emit_value(value, 0, "$", options, 0, out);
  if (!emitted) return std::unexpected(std::move(emitted.error()));
  if (options.trailing_newline) out.push_back('\n');
  return out;
}

}  // namespace lua::data

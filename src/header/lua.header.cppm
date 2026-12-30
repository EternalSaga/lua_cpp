// lua.header —— `.lua` 文件顶部 `--!` 头指令的解析与规范化写出。
//
// 设计边界（详见 `docs/规范-文件头与受控导入.md` §1）：
//   * **只扫文件顶部连续的 `--!` 行**，遇到第一条非 `--!` 行（空行、普通
//     `--` 注释、代码）立即停止——不做全文扫描，不发明第二套作用域；
//   * 允许前置 UTF-8 BOM 与首行 shebang（`#!...`）；
//   * 行号遵守 DIALECT：0-based，错误时 `HeaderError::line` 指向源文件实际行；
//   * 本模块零 VM 依赖（不 import lua.state / lua.vm），供 embed 与 data 共用。
module;
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module lua.header;

export namespace lua::header {

/// 严格全局指令。`Unspecified` = 没写；语义收紧由宿主在合并时裁决
/// （`Strict` 收紧为严格，`Compat` 不放宽宿主既定口径）。
enum class StrictDirective : std::uint8_t { Unspecified, Strict, Compat };

/// 解析后的文件头。角色词按原序保存（重复词在解析期就报错，不做静默去重）。
struct Header {
  StrictDirective strict = StrictDirective::Unspecified;
  std::vector<std::string> roles;
};

/// 头语法错误。`line` 是 0-based 源文件行号（含 BOM/shebang 占位）。
struct HeaderError {
  std::int64_t line = -1;
  std::string message;
};

}  // namespace lua::header

namespace lua::header::detail {

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

std::string_view trim(std::string_view s) {
  while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
  while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
  return s;
}

bool is_role_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
         c == '-';
}

std::vector<std::string_view> split_tokens(std::string_view s) {
  std::vector<std::string_view> out;
  std::size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    if (i >= s.size()) break;
    const std::size_t start = i;
    while (i < s.size() && s[i] != ' ' && s[i] != '\t') ++i;
    out.push_back(s.substr(start, i - start));
  }
  return out;
}

HeaderError error_at(std::int64_t line, std::string message) {
  return HeaderError{line, std::move(message)};
}

}  // namespace lua::header::detail

export namespace lua::header {

std::expected<Header, HeaderError> parse(std::string_view src) {
  using detail::error_at;

  Header h;
  std::size_t pos = 0;
  // BOM 只允许在文件最开头；不把它算进任何 token。
  if (src.size() >= 3 && static_cast<unsigned char>(src[0]) == 0xEF &&
      static_cast<unsigned char>(src[1]) == 0xBB &&
      static_cast<unsigned char>(src[2]) == 0xBF) {
    pos = 3;
  }

  std::int64_t line_no = 0;
  auto take_line = [&]() -> std::string_view {
    const std::size_t nl = src.find('\n', pos);
    const std::size_t end = nl == std::string_view::npos ? src.size() : nl;
    std::string_view line = src.substr(pos, end - pos);
    pos = nl == std::string_view::npos ? src.size() : nl + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    return line;
  };

  // 首行 shebang：仅当紧跟在 BOM 后、位于第 0 行时跳过。
  if (pos < src.size()) {
    const std::string_view first = take_line();
    if (!first.starts_with("#!")) {
      // 不是 shebang：把它放回去按普通 `--!` 行处理。
      pos = 0;
      if (src.size() >= 3 && static_cast<unsigned char>(src[0]) == 0xEF &&
          static_cast<unsigned char>(src[1]) == 0xBB &&
          static_cast<unsigned char>(src[2]) == 0xBF)
        pos = 3;
    } else {
      ++line_no;
    }
  }

  bool role_seen = false;
  while (pos < src.size()) {
    const std::string_view raw = take_line();
    const std::string_view line = detail::trim(raw);
    if (!line.starts_with("--!")) break;  // 第一条非 `--!` 行即停止扫描

    const auto tokens = detail::split_tokens(line.substr(3));
    if (tokens.empty())
      return std::unexpected(error_at(line_no, "empty header directive"));

    const std::string_view name = tokens[0];
    if (name == "strict" || name == "compat") {
      if (tokens.size() != 1) {
        return std::unexpected(error_at(
            line_no, "directive '--!" + std::string(name) +
                         "' takes no arguments"));
      }
      if (name == "strict")
        h.strict = StrictDirective::Strict;
      else if (h.strict != StrictDirective::Strict)
        h.strict = StrictDirective::Compat;  // 只能收紧：strict 不被 compat 放宽
    } else if (name == "role") {
      if (tokens.size() < 2)
        return std::unexpected(
            error_at(line_no, "'--!role' requires at least one token"));
      if (role_seen)
        return std::unexpected(
            error_at(line_no, "duplicate '--!role' declaration"));
      role_seen = true;
      for (std::size_t i = 1; i < tokens.size(); ++i) {
        const std::string_view tok = tokens[i];
        for (char c : tok) {
          if (!detail::is_role_char(c)) {
            return std::unexpected(error_at(
                line_no, "invalid role token '" + std::string(tok) +
                             "': only [a-z0-9_-] allowed"));
          }
        }
        for (const std::string& existing : h.roles) {
          if (existing == tok) {
            return std::unexpected(error_at(
                line_no, "duplicate role token '" + std::string(tok) + "'"));
          }
        }
        h.roles.emplace_back(tok);
      }
    } else {
      return std::unexpected(error_at(
          line_no, "unknown header directive '--!" + std::string(name) + "'"));
    }
    ++line_no;
  }

  return h;
}

std::string emit(const Header& h) {
  std::string out;
  if (h.strict == StrictDirective::Strict) {
    out += "--!strict\n";
  } else if (h.strict == StrictDirective::Compat) {
    out += "--!compat\n";
  }
  if (!h.roles.empty()) {
    out += "--!role";
    for (const std::string& r : h.roles) {
      out.push_back(' ');
      out += r;
    }
    out.push_back('\n');
  }
  return out;
}

}  // namespace lua::header

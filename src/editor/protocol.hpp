// LSP / DAP 共用的传输与位置工具。
//
// 两个协议都用 `Content-Length: N\r\n\r\n<body>` 的 framing；位置都按
// **UTF-16 code unit** 计列（LSP 的 character、DAP 的 column 相同），而本方言
// 的 AST/词法器给的是**字节偏移**。这里集中做换算，避免每个 handler 各写一份。
#pragma once

#include "json.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

namespace editor {

/// 从 stdin 读一条完整消息。返回 nullopt = EOF。
inline std::optional<std::string> read_message(std::FILE* in) {
  std::size_t content_length = 0;
  bool have_length = false;
  std::string line;
  for (;;) {
    line.clear();
    int c = 0;
    bool any = false;
    while ((c = std::fgetc(in)) != EOF) {
      any = true;
      if (c == '\n') break;
      line.push_back(static_cast<char>(c));
    }
    if (c == EOF && !any && line.empty()) return std::nullopt;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) {
      if (have_length) break;
      continue;  // 允许消息之间有空行
    }
    if (line.rfind("Content-Length:", 0) == 0) {
      content_length = static_cast<std::size_t>(
          std::strtoull(line.c_str() + 15, nullptr, 10));
      have_length = true;
    }
  }
  if (!have_length) return std::nullopt;
  std::string body(content_length, '\0');
  const std::size_t got = std::fread(body.data(), 1, content_length, in);
  if (got != content_length) return std::nullopt;
  return body;
}

/// 写一条消息。DAP 的调试线程与主线程都会写 stdout，所以加锁。
inline void write_message(std::FILE* out, std::string_view body,
                          std::mutex& mu) {
  std::lock_guard<std::mutex> lock(mu);
  std::fprintf(out, "Content-Length: %zu\r\n\r\n", body.size());
  std::fwrite(body.data(), 1, body.size(), out);
  std::fflush(out);
}

// ------------------------------ URI / 路径 ------------------------------

inline std::string uri_decode(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int hi = hex(s[i + 1]), lo = hex(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>(hi * 16 + lo));
        i += 2;
        continue;
      }
    }
    out.push_back(s[i]);
  }
  return out;
}

inline std::string uri_encode(std::string_view s) {
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' ||
        c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(hex[c >> 4]);
      out.push_back(hex[c & 15]);
    }
  }
  return out;
}

/// LSP 的 file URI → 本地路径。不是 file: 就原样返回（有些客户端发裸路径）。
inline std::string uri_to_path(std::string_view uri) {
  constexpr std::string_view kFile = "file://";
  if (uri.rfind(kFile, 0) != 0) return std::string(uri);
  std::string_view rest = uri.substr(kFile.size());
  // file:///home/x → rest = /home/x；file://host/x → 取最后一个 '/' 之后
  if (!rest.empty() && rest[0] != '/') {
    const auto slash = rest.find('/');
    rest = slash == std::string_view::npos ? std::string_view{} : rest.substr(slash);
  }
  return uri_decode(rest);
}

inline std::string path_to_uri(std::string_view path) {
  if (path.rfind("file://", 0) == 0) return std::string(path);
  return "file://" + uri_encode(path);
}

/// 把路径规范成比较用的绝对路径（不做 realpath，避免文件不存在时失败）。
/// 非绝对路径按进程 cwd 补全；`.` / `..` 只做字面折叠，不碰符号链接。
inline std::string normalize_path(std::string_view p) {
  std::string s(p);
  if (s.empty()) return s;
  if (s[0] != '/') {
    char cwd[4096];
    if (::getcwd(cwd, sizeof cwd) != nullptr) s = std::string(cwd) + "/" + s;
  }
  std::vector<std::string> parts;
  std::size_t i = 0;
  while (i <= s.size()) {
    const std::size_t j = s.find('/', i);
    const std::string part = s.substr(i, j == std::string::npos ? j : j - i);
    if (part == "..") {
      if (!parts.empty()) parts.pop_back();
    } else if (!part.empty() && part != ".") {
      parts.push_back(part);
    }
    if (j == std::string::npos) break;
    i = j + 1;
  }
  std::string out;
  for (const auto& part : parts) out += "/" + part;
  return out.empty() ? "/" : out;
}

// --------------------------- 行 / 列换算 ---------------------------

struct LineIndex {
  /// 每行起始字节偏移；最后一项 = 源码长度。
  std::vector<std::size_t> starts;

  explicit LineIndex(std::string_view src) {
    starts.push_back(0);
    for (std::size_t i = 0; i < src.size(); ++i)
      if (src[i] == '\n') starts.push_back(i + 1);
    if (starts.back() != src.size()) starts.push_back(src.size());
  }

  std::size_t line_count() const {
    return starts.empty() ? 0 : starts.size() - 1;
  }

  /// 0-based 行号 → 行首字节偏移（越界夹到最后一行）。
  std::size_t line_start(std::int64_t line) const {
    if (starts.empty()) return 0;
    if (line < 0) return starts.front();
    if (static_cast<std::size_t>(line) >= starts.size()) return starts.back();
    return starts[static_cast<std::size_t>(line)];
  }

  /// 字节偏移 → 0-based 行号。
  std::int64_t line_of(std::size_t off) const {
    if (starts.empty()) return 0;
    auto it = std::upper_bound(starts.begin(), starts.end(), off);
    return static_cast<std::int64_t>(it - starts.begin()) - 1;
  }
};

/// UTF-8 字节序列 → 该字节处对应的 UTF-16 code unit 列（0-based）。
/// `off` 必须落在行内；停在多字节字符中间时按该字符起点算。
inline std::int64_t utf16_col(std::string_view src, std::size_t line_start,
                              std::size_t off) {
  std::int64_t col = 0;
  for (std::size_t i = line_start; i < off && i < src.size();) {
    const unsigned char c = static_cast<unsigned char>(src[i]);
    std::size_t len = 1;
    if (c < 0x80) len = 1;
    else if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    // 4 字节 UTF-8 字符在 UTF-16 里是代理对 ⇒ 占 2 列。
    col += (len == 4) ? 2 : 1;
    i += len;
  }
  return col;
}

/// UTF-16 列 → 字节偏移（夹到行末）。
inline std::size_t offset_of_utf16(std::string_view src, std::size_t line_start,
                                   std::size_t line_end, std::int64_t col) {
  std::int64_t c = 0;
  std::size_t i = line_start;
  while (i < line_end && c < col) {
    const unsigned char ch = static_cast<unsigned char>(src[i]);
    std::size_t len = 1;
    if (ch < 0x80) len = 1;
    else if ((ch & 0xE0) == 0xC0) len = 2;
    else if ((ch & 0xF0) == 0xE0) len = 3;
    else if ((ch & 0xF8) == 0xF0) len = 4;
    c += (len == 4) ? 2 : 1;
    i += len;
  }
  return std::min(i, line_end);
}

/// 把字节区间 [start,end) 变成 LSP Range（0-based 行列 + UTF-16）。
inline Json lsp_range(std::string_view src, const LineIndex& idx,
                      std::size_t start, std::size_t end) {
  const auto line_a = static_cast<std::size_t>(idx.line_of(start));
  const auto line_b = static_cast<std::size_t>(idx.line_of(end));
  const std::size_t la = idx.line_start(static_cast<std::int64_t>(line_a));
  const std::size_t lb = idx.line_start(static_cast<std::int64_t>(line_b));
  const auto ca = utf16_col(src, la, start);
  const auto cb = utf16_col(src, lb, end);
  return Json{{"start", {{"line", line_a}, {"character", ca}}},
              {"end", {{"line", line_b}, {"character", cb}}}};
}

}  // namespace editor

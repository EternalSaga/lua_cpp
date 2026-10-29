// luacpp — 方言编译器 CLI（M4b，ADR-0007/0011）。
//
//   luacpp [-p] [-l|-ll] [-o out] [--lua55-compat] file...
//
// 默认严格（ADR-0011：禁隐式全局）；--lua55-compat 恢复参考 5.5 语义
// （差分网跑这个）。-l 反汇编（方言 0-based pc/行）；-ll 含调试段；
// -o 输出方言字节码（版本 0xD5，与参考 chunk 互斥）。
// 错误渲染：`luacpp: <file>:<line>: <body>`——行号 0-based（方言）。
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

import lua.ast;
import lua.dump;
import lua.parse;
import lua.proto;

namespace {
int usage() {
  std::fprintf(
      stderr,
      "usage: luacpp [-p] [-l|-ll] [-o out] [--lua55-compat] file...\n");
  return 2;
}
// luaL_loadfilex 语义：跳 BOM；首行 '#' 则跳过并补一个 '\n'（行号保留，
// lauxlib.c:838 skipcomment + buff 补行）
void loadfile_semantics(std::string& src) {
  if (src.starts_with("\xEF\xBB\xBF")) src.erase(0, 3);
  if (!src.empty() && src[0] == '#') {
    const auto nl = src.find('\n');
    src = (nl == std::string::npos) ? std::string("\n")
                                    : std::string("\n") + src.substr(nl + 1);
  }
}
}  // namespace

int main(int argc, char** argv) {
  bool listing = false, full = false, compat = false;
  std::string out;
  std::vector<std::string> files;
  for (int i = 1; i < argc; i++) {
    const std::string a = argv[i];
    if (a == "-p") {
      continue;  // 仅语法检查：无额外动作，成功即静默
    } else if (a == "-l") {
      listing = true;
    } else if (a == "-ll") {
      listing = true;
      full = true;
    } else if (a == "-o") {
      if (++i == argc) return usage();
      out = argv[i];
    } else if (a == "--lua55-compat") {
      compat = true;
    } else if (a == "--strict") {
      compat = false;  // 方言默认，显式亦可
    } else if (!a.empty() && a[0] == '-' && a != "-") {
      return usage();
    } else {
      files.emplace_back(a);
    }
  }
  if (files.empty()) return usage();
  if (!out.empty() && files.size() > 1) {
    std::fprintf(stderr, "luacpp: cannot output a file from multiple inputs\n");
    return 1;
  }

  for (const auto& f : files) {
    std::ifstream in(f, std::ios::binary);
    if (!in) {
      std::fprintf(stderr, "luacpp: cannot open %s\n", f.c_str());
      return 1;
    }
    std::string text{(std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>()};
    loadfile_semantics(text);

    lua::ast::Arena arena;
    lua::parse::Parser::Options opts;
    opts.default_strict = !compat;  // 方言默认严格（ADR-0011）
    lua::parse::Parser p(text, "@" + f, arena, opts);
    auto chunk = p.parse_chunk();
    if (!chunk) {
      const auto& e = chunk.error();
      if (e.line < 0)  // luaG_runerror 通道：无位置前缀
        std::fprintf(stderr, "luacpp: %s\n", e.body.c_str());
      else
        std::fprintf(stderr, "luacpp: %s:%lld: %s\n", f.c_str(),
                     static_cast<long long>(e.line), e.body.c_str());
      return 1;
    }
    auto proto = p.take_proto();

    if (listing)
      std::fputs(lua::dump::print(*proto, full).c_str(), stdout);
    if (!out.empty()) {
      std::vector<std::uint8_t> bytes;
      lua::dump::write(bytes, *proto, /*strip=*/false);
      std::ofstream o(out, std::ios::binary);
      o.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
      if (!o) {
        std::fprintf(stderr, "luacpp: cannot write %s\n", out.c_str());
        return 1;
      }
    }
  }
  return 0;
}

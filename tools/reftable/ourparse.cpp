// ourparse — 语法差分本侧：lua::parse（方言原生，行 0-based）。
// 协议与 parsedriver.c 相同（C <hexchunk> <hexsrc>），输出格式相同；
// 行号映射由 parsediff.py 负责。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

import lua.ast;
import lua.parse;

static std::string unhex(const char* s) {
  auto hexd = [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
  };
  std::string out;
  for (std::size_t i = 0; hexd(s[2 * i]) && hexd(s[2 * i + 1]); i++) {
    char b[3] = {s[2 * i], s[2 * i + 1], 0};
    out += static_cast<char>(std::strtol(b, nullptr, 16));
  }
  return out;
}
static void hexout(const unsigned char* p, std::size_t n) {
  for (std::size_t i = 0; i < n; i++) std::printf("%02x", p[i]);
}

int main(int argc, char** argv) {
  const bool sexp = argc > 1 && std::strcmp(argv[1], "--sexp") == 0;
  char* line = nullptr;
  std::size_t cap = 0;
  while (::getline(&line, &cap, stdin) >= 0) {
    if (line[0] == '\n' || line[0] == '\0') continue;
    if (line[0] != 'C' || line[1] != ' ') {
      std::fprintf(stderr, "bad: %.20s\n", line);
      return 1;
    }
    char* sp2 = std::strchr(line + 2, ' ');
    if (sp2 == nullptr) { std::fprintf(stderr, "bad fields\n"); return 1; }
    *sp2 = '\0';
    const std::string chunk = unhex(line + 2);
    const std::string src = unhex(sp2 + 1);
    std::printf("= %s\n", line + 2);
    lua::ast::Arena arena;
    lua::parse::Parser p(src, chunk, arena);
    if (auto c = p.parse_chunk(); c) {
      if (sexp) {
        lua::ast::Printer pr;
        std::printf("S %s\n", pr.to_sexp(**c).c_str());
      }
      std::printf("OK\n");
    } else {
      const auto& e = c.error();
      if (e.line < 0) {  // luaG_runerror 通道：无前缀（对端 ERRRAW）
        std::printf("ERRRAW ");
        hexout(reinterpret_cast<const unsigned char*>(e.body.data()),
               e.body.size());
        std::printf("\n");
      } else {
        std::printf("ERR %lld ", static_cast<long long>(e.line));
        hexout(reinterpret_cast<const unsigned char*>(e.body.data()),
               e.body.size());
        std::printf("\n");
      }
    }
    std::fflush(stdout);
  }
  std::free(line);
  return 0;
}

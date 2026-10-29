// ourtok — 词法差分本侧：lua::lex（方言原生，行 0-based）。
// 协议与 tokdump_ref.c 相同（C <hexchunk> <hexsrc>），输出格式相同；
// 行号映射由 lexdiff.py 负责。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

import lua.lex;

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

int main() {
  char* line = nullptr;
  std::size_t cap = 0;
  while (::getline(&line, &cap, stdin) >= 0) {
    if (line[0] == '\n' || line[0] == '\0') continue;
    if (line[0] != 'C' || line[1] != ' ') {
      std::fprintf(stderr, "bad: %.20s\n", line);
      return 1;
    }
    char* sp2 = std::strchr(line + 2, ' ');  // chunk 与 src 之间的空格
    if (sp2 == nullptr) { std::fprintf(stderr, "bad fields\n"); return 1; }
    *sp2 = '\0';
    const std::string chunk = unhex(line + 2);
    const std::string src = unhex(sp2 + 1);  // 只认完整 hex 对，行尾 \n 自然丢弃
    std::printf("= %s\n", line + 2);
    std::fflush(stdout);
    lua::lex::Lexer lx(src, chunk);
    for (;;) {
      auto t = lx.next_token();
      if (!t) {
        std::printf("ERR %lld ", static_cast<long long>(t.error().line));
        const auto& body = t.error().body;
        hexout(reinterpret_cast<const unsigned char*>(body.data()), body.size());
        std::printf("\n");
        break;
      }
      std::printf("T %s %lld ", lua::lex::token_str(t->kind).c_str(),
                  static_cast<long long>(t->line));
      switch (t->kind) {
        case lua::lex::TK_NAME:
        case lua::lex::TK_STRING:
          hexout(reinterpret_cast<const unsigned char*>(t->text.data()),
                 t->text.size());
          break;
        case lua::lex::TK_INT:
          std::printf("%lld", static_cast<long long>(t->i));
          break;
        case lua::lex::TK_FLT: {
          unsigned long long b;
          std::memcpy(&b, &t->n, 8);
          std::printf("%016llx", b);
          break;
        }
        default:
          std::printf("-");
      }
      std::printf("\n");
      if (t->kind == lua::lex::TK_EOS) {
        std::printf("OK\n");
        break;
      }
    }
  }
  std::free(line);
  return 0;
}

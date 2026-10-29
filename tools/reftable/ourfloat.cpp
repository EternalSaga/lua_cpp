// ourfloat — 浮点 I/O 差分本侧：lua::num（tostringbuffFloat/str2num 移植）
// 执行与 floatdriver.c 相同的协议。协议注释见 floatdriver.c 头。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

import lua.num;

static void hexout(const unsigned char* p, std::size_t n) {
  for (std::size_t i = 0; i < n; i++) std::printf("%02x", p[i]);
}

static std::string unhex(const char* s) {
  if (std::strcmp(s, "-") == 0) return "";  // 空串哨兵
  std::string out;
  for (std::size_t i = 0; s[2 * i] != '\0'; i++) {
    char b[3] = {s[2 * i], s[2 * i + 1], 0};
    out += static_cast<char>(std::strtol(b, nullptr, 16));
  }
  return out;
}

int main() {
  char arg[4096], hexs[4096];
  unsigned long long v;
  while (std::fgets(arg, sizeof arg, stdin)) {
    if (std::sscanf(arg, " f %llu", &v) == 1 ||
        std::sscanf(arg, " i %llu", &v) == 1) {
      char buf[128];
      std::size_t len;
      if (arg[0] == 'f') {
        union {
          unsigned long long u;
          double d;
        } cv;
        cv.u = v;
        len = lua::num::float_tostr(cv.d, buf, sizeof buf);
      } else {
        union {
          unsigned long long u;
          long long i;
        } cv;
        cv.u = v;
        len = lua::num::int_tostr(cv.i, buf, sizeof buf);
      }
      std::printf("T ");
      hexout(reinterpret_cast<const unsigned char*>(buf), len);
      std::printf("\n");
    } else if (std::sscanf(arg, " p %4095s", hexs) == 1) {
      const std::string s = unhex(hexs);
      const auto r = lua::num::str2num(s.c_str());
      using Kind = decltype(r)::Kind;
      switch (r.kind) {
        case Kind::none: std::printf("P -\n"); break;
        case Kind::integer: {
          union {
            unsigned long long u;
            long long i;
          } cv;
          cv.i = r.i;
          std::printf("P i %llu\n", cv.u);
          break;
        }
        case Kind::flt: {
          union {
            unsigned long long u;
            double d;
          } cv;
          cv.d = r.n;
          std::printf("P f %llu\n", cv.u);
          break;
        }
      }
    } else if (arg[0] != '\n') {
      std::fprintf(stderr, "bad line: %s", arg);
      return 1;
    }
  }
  return 0;
}
